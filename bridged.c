/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * A serial bridge provider: reports the USB-serial adapters this machine has
 * and runs a serial2mqtt on one when a client asks for it.
 *
 *	bridged [-n name] [-t base] [-s serial2mqtt] [-r root] <broker_ip>
 *
 * Messages are bridge.proto, nanopb encoded:
 *
 *	<base>/<name>/state	State, retained, on a change and every minute
 *	<base>/<name>/req	Request, answered with a Reply on its reply_to
 *
 * name is the hostname unless -n says otherwise, base is "clank/bridges".
 * -r looks for sys/ and dev/ under a directory instead of /, for testing.
 *
 * A bridge names its adapter by USB path or serial number rather than by
 * ttyUSB number, which moves between boots. A wanted bridge whose adapter is
 * not plugged in waits for it, and one whose serial2mqtt exits is started
 * again. The serial2mqtts die with bridged (PR_SET_PDEATHSIG), so a restarted
 * bridged never finds strays holding its ports. What is wanted is not kept
 * across a restart: the clients ask again.
 *
 * The connection's Last Will is an empty retained state, so a bridged that
 * dies or loses the network takes its retained state off the broker with it.
 */
#ifndef SMOLMQTT_KEEPALIVE
#define SMOLMQTT_KEEPALIVE	30
#endif
#include "smolmqtt.h"

#ifndef NOLIBC
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#endif

#include "inc/fs.h"
#include "inc/paths.h"

#include "nanopb/pb_decode.h"
#include "nanopb/pb_encode.h"
#include "bridge.pb.h"

#define USAGE	"usage: %s [-n name] [-t base] [-s serial2mqtt] [-r root] " \
		"<broker_ip>\n"

/* Under -r's directory, or / */
static char tty_class[160] = "/sys/class/tty";
static char usb_devices[160] = "/sys/bus/usb/devices";
static char dev_dir[160] = "/dev";

/* How often to look for adapters coming and going */
#define RESCAN_S		2
/* Between a serial2mqtt exiting and starting it again */
#define RESTART_S		5
/* The retained state is published at least this often, so uptime is live */
#define REFRESH_S		60
/* serial2mqtt -d's ceiling */
#define PACE_MAX_MS		10000

#define RECONNECT_MIN_S		1
#define RECONNECT_MAX_S		30

#define MAX_ADAPTERS	\
	(sizeof(((bridgectl_State *) 0)->adapters) / sizeof(bridgectl_Adapter))
#define MAX_BRIDGES	\
	(sizeof(((bridgectl_State *) 0)->bridges) / sizeof(bridgectl_Bridge))

struct bridge {
	bool used;
	bridgectl_Bridge b;
	long next_start;
};

struct bridged {
	struct smolmqtt m;
	const char *broker;
	const char *serial2mqtt;
	char **envp;
	char name[32];
	char topic_state[128];
	char topic_req[128];
	char topic_rsp[128];
	long started;

	bridgectl_Adapter adapters[MAX_ADAPTERS];
	unsigned int n_adapters;
	struct bridge bridges[MAX_BRIDGES];

	uint32_t seq;
	uint8_t last[bridgectl_State_size];
	size_t last_len;
	long last_publish;
};

static long now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long) ts.tv_sec;
}

/* strncpy that always terminates and says whether it all fitted */
static bool copy_str(char *dst, size_t len, const char *src)
{
	size_t n = strlen(src);

	if (n >= len) {
		memcpy(dst, src, len - 1);
		dst[len - 1] = '\0';
		return false;
	}
	memcpy(dst, src, n + 1);
	return true;
}

/* MQTT wildcards and levels have no place in a name or a bridge's topic */
static bool has_any(const char *s, const char *set)
{
	for (; *s; s++)
		if (strchr(set, *s))
			return true;
	return false;
}

/* -- adapters ------------------------------------------------------------ */

static bool read_attr(const char *dir, const char *name, char *out,
		      size_t len)
{
	out[0] = '\0';
	return read_file_in(dir, name, out, len);
}

static unsigned int read_hex_attr(const char *dir, const char *name)
{
	char buf[16];
	unsigned int v = 0;
	const char *p;

	if (!read_attr(dir, name, buf, sizeof(buf)))
		return 0;
	for (p = buf; *p; p++) {
		int d = *p >= '0' && *p <= '9' ? *p - '0' :
			*p >= 'a' && *p <= 'f' ? *p - 'a' + 10 :
			*p >= 'A' && *p <= 'F' ? *p - 'A' + 10 : -1;

		if (d < 0)
			break;
		v = v * 16 + (unsigned int) d;
	}
	return v;
}

/*
 * /sys/class/tty/ttyUSB1 links to
 * ../../devices/pci0000:00/0000:00:02.1/usb3/3-1/3-1:1.0/ttyUSB1/tty/ttyUSB1:
 * the USB device is the component whose interface follows it, "3-1" then
 * "3-1:1.0". A colon alone is not enough: the PCI components have them too.
 */
static bool usb_path_of(const char *tty, char *out, size_t len)
{
	char link[256], path[256];
	char *p, *slash, *prev = NULL;
	ssize_t n;

	if (!path_join(path, sizeof(path), tty_class, tty))
		return false;
	n = readlink(path, link, sizeof(link) - 1);
	if (n <= 0)
		return false;
	link[n] = '\0';

	for (p = link; p; p = slash ? slash + 1 : NULL) {
		slash = strchr(p, '/');
		if (slash)
			*slash = '\0';
		if (prev && !strncmp(p, prev, strlen(prev)) &&
		    p[strlen(prev)] == ':')
			return copy_str(out, len, prev);
		prev = p;
	}
	return false;
}

static void driver_of(const char *tty, char *out, size_t len)
{
	char link[256], path[256];
	ssize_t n;

	out[0] = '\0';
	if (snprintf(path, sizeof(path), "%s/%s/device/driver", tty_class, tty) >=
	    (int) sizeof(path))
		return;
	n = readlink(path, link, sizeof(link) - 1);
	if (n <= 0)
		return;
	link[n] = '\0';
	copy_str(out, len, path_basename(link));
}

static int scan_one(const char *name, int dirfd, void *priv)
{
	struct bridged *d = priv;
	bridgectl_Adapter *a;
	char dev[128];

	(void) dirfd;

	if (strncmp(name, "ttyUSB", 6) && strncmp(name, "ttyACM", 6))
		return 0;
	if (d->n_adapters >= MAX_ADAPTERS)
		return 1;

	a = &d->adapters[d->n_adapters];
	memset(a, 0, sizeof(*a));
	copy_str(a->tty, sizeof(a->tty), name);
	driver_of(name, a->driver, sizeof(a->driver));

	if (usb_path_of(name, a->usb_path, sizeof(a->usb_path)) &&
	    path_join(dev, sizeof(dev), usb_devices, a->usb_path)) {
		a->vid = read_hex_attr(dev, "idVendor");
		a->pid = read_hex_attr(dev, "idProduct");
		read_attr(dev, "serial", a->serial, sizeof(a->serial));
		read_attr(dev, "manufacturer", a->manufacturer,
			  sizeof(a->manufacturer));
		read_attr(dev, "product", a->product, sizeof(a->product));
	}

	d->n_adapters++;
	return 0;
}

static void scan_adapters(struct bridged *d)
{
	unsigned int i, j;

	d->n_adapters = 0;
	iterate_dir(tty_class, scan_one, d);

	/* readdir order is not stable; the state should not flap with it */
	for (i = 1; i < d->n_adapters; i++) {
		bridgectl_Adapter a = d->adapters[i];

		for (j = i; j && strcmp(d->adapters[j - 1].tty, a.tty) > 0; j--)
			d->adapters[j] = d->adapters[j - 1];
		d->adapters[j] = a;
	}
}

/* "usb:2-1", "serial:A9BKSP82" or "tty:ttyUSB3" */
static bool selector_valid(const char *sel)
{
	return (!strncmp(sel, "usb:", 4) && sel[4]) ||
	       (!strncmp(sel, "serial:", 7) && sel[7]) ||
	       (!strncmp(sel, "tty:", 4) && sel[4]);
}

static const bridgectl_Adapter *resolve(struct bridged *d, const char *sel)
{
	unsigned int i;

	for (i = 0; i < d->n_adapters; i++) {
		const bridgectl_Adapter *a = &d->adapters[i];

		if ((!strncmp(sel, "usb:", 4) && !strcmp(sel + 4, a->usb_path)) ||
		    (!strncmp(sel, "serial:", 7) && a->serial[0] &&
		     !strcmp(sel + 7, a->serial)) ||
		    (!strncmp(sel, "tty:", 4) && !strcmp(sel + 4, a->tty)))
			return a;
	}
	return NULL;
}

/* -- bridges ------------------------------------------------------------- */

static int spawn(struct bridged *d, struct bridge *br)
{
	char dev[192], baud[16], pace[16];
	char *argv[12];
	pid_t pid;
	int i = 0;

	snprintf(dev, sizeof(dev), "%s/%s", dev_dir, br->b.tty);
	snprintf(baud, sizeof(baud), "%u", (unsigned int) br->b.baud);
	snprintf(pace, sizeof(pace), "%u", (unsigned int) br->b.pace_ms);

	argv[i++] = (char *) d->serial2mqtt;
	argv[i++] = "-b";
	argv[i++] = baud;
	argv[i++] = "-m";
	argv[i++] = "ascii";
	if (br->b.pace_ms) {
		argv[i++] = "-d";
		argv[i++] = pace;
	}
	argv[i++] = dev;
	argv[i++] = (char *) d->broker;
	argv[i++] = br->b.topic;
	argv[i] = NULL;

	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		/* A bridged that dies takes its bridges with it */
		prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0);
		if (getppid() == 1)
			_exit(1);
		/* An ignored signal stays ignored across exec */
		sigaction(SIGPIPE, &(struct sigaction){ .sa_handler = SIG_DFL },
			  NULL);
		execve(d->serial2mqtt, argv, d->envp);
		error("cannot run %s: %d\n", d->serial2mqtt, errno);
		_exit(127);
	}

	printf("%s: started serial2mqtt %d on %s at %s, pacing %s ms\n",
	       br->b.topic, (int) pid, dev, baud, pace);
	fflush(stdout);
	br->b.pid = pid;
	br->b.starts++;
	br->b.status = bridgectl_BridgeStatus_BRIDGE_RUNNING;
	return 0;
}

static void reap(struct bridged *d)
{
	unsigned int i;
	int status;
	pid_t pid;

	while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
		for (i = 0; i < MAX_BRIDGES; i++) {
			struct bridge *br = &d->bridges[i];

			if (!br->used || br->b.pid != pid)
				continue;
			printf("%s: serial2mqtt %d exited, status 0x%x\n",
			       br->b.topic, (int) pid, status);
			fflush(stdout);
			br->b.pid = 0;
			br->b.last_exit = status;
			br->b.status = bridgectl_BridgeStatus_BRIDGE_RESTARTING;
			br->next_start = now_s() + RESTART_S;
		}
	}
}

/* Start what is wanted and not running, if its adapter is here */
static void reconcile(struct bridged *d)
{
	long now = now_s();
	unsigned int i;

	for (i = 0; i < MAX_BRIDGES; i++) {
		struct bridge *br = &d->bridges[i];
		const bridgectl_Adapter *a;

		if (!br->used || br->b.pid)
			continue;

		a = resolve(d, br->b.adapter);
		if (!a) {
			br->b.tty[0] = '\0';
			br->b.status = bridgectl_BridgeStatus_BRIDGE_NO_ADAPTER;
			continue;
		}
		copy_str(br->b.tty, sizeof(br->b.tty), a->tty);
		if (now < br->next_start)
			continue;
		if (spawn(d, br)) {
			error("%s: fork failed: %d\n", br->b.topic, errno);
			br->b.status = bridgectl_BridgeStatus_BRIDGE_RESTARTING;
			br->next_start = now + RESTART_S;
		}
	}
}

static struct bridge *find_bridge(struct bridged *d, const char *topic)
{
	unsigned int i;

	for (i = 0; i < MAX_BRIDGES; i++)
		if (d->bridges[i].used &&
		    !strcmp(d->bridges[i].b.topic, topic))
			return &d->bridges[i];
	return NULL;
}

static bridgectl_Result bridge_up(struct bridged *d,
				  const bridgectl_BridgeUp *up,
				  char *msg, size_t len)
{
	const bridgectl_Adapter *a;
	struct bridge *br = NULL;
	unsigned int i;

	if (!up->topic[0] || has_any(up->topic, "#+") ||
	    !selector_valid(up->adapter) || up->baud > 4000000 ||
	    up->pace_ms > PACE_MAX_MS) {
		snprintf(msg, len, "need a topic, usb:, serial: or tty:, and a "
			 "pacing of at most %d ms", PACE_MAX_MS);
		return bridgectl_Result_RESULT_BAD_REQUEST;
	}
	if (find_bridge(d, up->topic)) {
		snprintf(msg, len, "%s is already bridged", up->topic);
		return bridgectl_Result_RESULT_BUSY;
	}

	a = resolve(d, up->adapter);
	for (i = 0; i < MAX_BRIDGES; i++) {
		struct bridge *o = &d->bridges[i];

		if (!o->used) {
			if (!br)
				br = o;
			continue;
		}
		if (!strcmp(o->b.adapter, up->adapter) ||
		    (a && !strcmp(o->b.tty, a->tty))) {
			snprintf(msg, len, "%s is bridged to %s", up->adapter,
				 o->b.topic);
			return bridgectl_Result_RESULT_BUSY;
		}
	}
	if (!br) {
		snprintf(msg, len, "no room for another bridge");
		return bridgectl_Result_RESULT_FULL;
	}

	memset(br, 0, sizeof(*br));
	br->used = true;
	copy_str(br->b.topic, sizeof(br->b.topic), up->topic);
	copy_str(br->b.adapter, sizeof(br->b.adapter), up->adapter);
	br->b.baud = up->baud ? up->baud : 115200;
	br->b.pace_ms = up->pace_ms;
	reconcile(d);

	snprintf(msg, len, a ? "bridging %s" : "waiting for %s", up->adapter);
	return bridgectl_Result_RESULT_OK;
}

static bridgectl_Result bridge_down(struct bridged *d,
				    const bridgectl_BridgeDown *down,
				    char *msg, size_t len)
{
	struct bridge *br = find_bridge(d, down->topic);

	if (!br) {
		snprintf(msg, len, "no bridge on %s", down->topic);
		return bridgectl_Result_RESULT_NOT_FOUND;
	}
	if (br->b.pid) {
		kill(br->b.pid, SIGTERM);
		printf("%s: stopped serial2mqtt %d\n", br->b.topic,
		       (int) br->b.pid);
		fflush(stdout);
	}
	/* Its exit is reaped later and matches nothing */
	br->used = false;
	snprintf(msg, len, "stopped %s", down->topic);
	return bridgectl_Result_RESULT_OK;
}

/* -- state --------------------------------------------------------------- */

static void fill_state(struct bridged *d, bridgectl_State *st)
{
	unsigned int i;

	memset(st, 0, sizeof(*st));
	st->version = bridgectl_Version_VERSION_CURRENT;
	copy_str(st->name, sizeof(st->name), d->name);
	st->seq = d->seq;
	st->uptime = (uint32_t) (now_s() - d->started);
	st->adapters_count = d->n_adapters;
	memcpy(st->adapters, d->adapters, d->n_adapters * sizeof(d->adapters[0]));
	for (i = 0; i < MAX_BRIDGES; i++)
		if (d->bridges[i].used)
			st->bridges[st->bridges_count++] = d->bridges[i].b;
}

static bool encode(const pb_msgdesc_t *fields, const void *msg, size_t size,
		   uint8_t *buf, size_t len, size_t *out)
{
	pb_encode_ctx_t s;

	pb_init_encode_ctx_for_buffer(&s, buf, (pb_size_t) len);
	if (!pb_encode_s(&s, fields, msg, size)) {
		error("encode failed: %s\n", PB_GET_ERROR(&s));
		return false;
	}
	*out = s.bytes_written;
	return true;
}

/*
 * Retained, so a client that subscribes later still sees it. Published when
 * something in it other than the counters changed, when forced (a new
 * connection, whose broker may have lost the retained copy), and every
 * REFRESH_S anyway: a list reads the retained copy, so without this an idle
 * provider's uptime is the one it had when it last changed.
 */
static int publish_state(struct bridged *d, bool force)
{
	static bridgectl_State st;
	static uint8_t buf[bridgectl_State_size];
	size_t len;

	fill_state(d, &st);
	st.seq = 0;
	st.uptime = 0;
	if (!encode(bridgectl_State_fields, &st, sizeof(st), buf, sizeof(buf),
		    &len))
		return 0;
	if (!force && now_s() - d->last_publish < REFRESH_S &&
	    len == d->last_len && !memcmp(buf, d->last, len))
		return 0;
	d->last_publish = now_s();
	memcpy(d->last, buf, len);
	d->last_len = len;

	st.seq = ++d->seq;
	st.uptime = (uint32_t) (now_s() - d->started);
	if (!encode(bridgectl_State_fields, &st, sizeof(st), buf, sizeof(buf),
		    &len))
		return 0;
	return smolmqtt_publish(&d->m, d->topic_state, buf, (uint32_t) len, 1,
				true);
}

/* -- requests ------------------------------------------------------------ */

static void on_request(struct smolmqtt *m, const struct smolmqtt_message *msg,
		       void *priv)
{
	static bridgectl_Request req;
	static bridgectl_Reply rep;
	static uint8_t buf[bridgectl_Reply_size];
	struct bridged *d = priv;
	pb_decode_ctx_t s;
	const char *to;
	size_t len;

	memset(&req, 0, sizeof(req));
	memset(&rep, 0, sizeof(rep));
	rep.version = bridgectl_Version_VERSION_CURRENT;

	pb_init_decode_ctx_for_buffer(&s, msg->payload,
				      (pb_size_t) msg->payload_len);
	if (!pb_decode(&s, bridgectl_Request_fields, &req)) {
		/* Nobody to tell: reply_to is in what could not be read */
		error("bad request: %s\n", PB_GET_ERROR(&s));
		return;
	}
	rep.id = req.id;

	/* An older client's request just has no fields from after its time */
	if (req.version < bridgectl_Version_VERSION_1 ||
	    req.version > bridgectl_Version_VERSION_CURRENT) {
		rep.result = bridgectl_Result_RESULT_VERSION;
		snprintf(rep.message, sizeof(rep.message),
			 "version %d, this takes 1 to %d", (int) req.version,
			 (int) bridgectl_Version_VERSION_CURRENT);
	} else {
		switch (req.which_op) {
		case bridgectl_Request_query_tag:
			rep.result = bridgectl_Result_RESULT_OK;
			break;
		case bridgectl_Request_up_tag:
			rep.result = bridge_up(d, &req.op.up, rep.message,
					       sizeof(rep.message));
			break;
		case bridgectl_Request_down_tag:
			rep.result = bridge_down(d, &req.op.down, rep.message,
						 sizeof(rep.message));
			break;
		default:
			rep.result = bridgectl_Result_RESULT_BAD_REQUEST;
			snprintf(rep.message, sizeof(rep.message),
				 "unknown request");
		}
	}

	fill_state(d, &rep.state);
	rep.has_state = true;
	to = req.reply_to[0] ? req.reply_to : d->topic_rsp;
	if (encode(bridgectl_Reply_fields, &rep, sizeof(rep), buf, sizeof(buf),
		   &len) &&
	    smolmqtt_publish(m, to, buf, (uint32_t) len, 0, false))
		error("cannot reply on %s\n", to);
}

/* -- the broker ---------------------------------------------------------- */

static int broker_connect(struct bridged *d)
{
	struct smolmqtt_will will = {
		.topic = d->topic_state,
		.qos = 1,
		.retain = true,
	};
	char clientid[64];
	int ret;

	snprintf(clientid, sizeof(clientid), "bridged-%s-%d", d->name,
		 (int) getpid());
	ret = smolmqtt_connect_will(&d->m, d->broker, 1883, clientid, &will);
	if (ret) {
		error("connect failed: %d\n", ret);
		return ret;
	}
	ret = smolmqtt_subscribe(&d->m, d->topic_req, 0);
	if (!ret)
		ret = publish_state(d, true);
	if (ret) {
		error("subscribe/publish failed: %d\n", ret);
		smolmqtt_disconnect(&d->m);
	}
	return ret;
}

/* Bridges are looked after while the broker is away */
static void housekeep(struct bridged *d, long *next_scan)
{
	reap(d);
	if (now_s() >= *next_scan) {
		scan_adapters(d);
		*next_scan = now_s() + RESCAN_S;
	}
	reconcile(d);
}

static int broker_reconnect(struct bridged *d, long *next_scan)
{
	unsigned int wait = RECONNECT_MIN_S;

	for (;;) {
		long until = now_s() + wait;
		int ret;

		while (now_s() < until) {
			nanosleep(&(struct timespec){ 1, 0 }, NULL);
			housekeep(d, next_scan);
		}
		ret = broker_connect(d);
		if (!ret)
			return 0;
		if (ret == -SMOLMQTT_ERR_BADADDR)
			return ret;
		if (d->m.fd >= 0) {
			close(d->m.fd);
			d->m.fd = -1;
		}
		if (wait < RECONNECT_MAX_S)
			wait = wait * 2 > RECONNECT_MAX_S ? RECONNECT_MAX_S :
			       wait * 2;
	}
}

static void default_name(char *out, size_t len)
{
	struct utsname u;

	if (uname(&u) || !u.nodename[0])
		copy_str(out, len, "bridged");
	else
		copy_str(out, len, u.nodename);
}

int main(int argc, char **argv, char **envp)
{
	static struct bridged d;
	const char *base = "clank/bridges";
	long next_scan = 0;
	struct pollfd pfd;
	int ret, opt;

	d.serial2mqtt = "/bin/serial2mqtt";
	d.envp = envp;
	d.m.fd = -1;
	d.started = now_s();
	default_name(d.name, sizeof(d.name));

	while ((opt = getopt(argc, argv, "n:r:s:t:")) != -1) {
		switch (opt) {
		case 'n':
			if (!copy_str(d.name, sizeof(d.name), optarg) ||
			    has_any(optarg, "/#+")) {
				error("not a name: %s\n", optarg);
				return 1;
			}
			break;
		case 'r':
			if (strlen(optarg) > 100) {
				error("too long: %s\n", optarg);
				return 1;
			}
			snprintf(tty_class, sizeof(tty_class),
				 "%s/sys/class/tty", optarg);
			snprintf(usb_devices, sizeof(usb_devices),
				 "%s/sys/bus/usb/devices", optarg);
			snprintf(dev_dir, sizeof(dev_dir), "%s/dev", optarg);
			break;
		case 's':
			d.serial2mqtt = optarg;
			break;
		case 't':
			base = optarg;
			break;
		default:
			usage(USAGE, argv[0]);
			return 1;
		}
	}
	if (argc - optind != 1) {
		usage(USAGE, argv[0]);
		return 1;
	}
	d.broker = argv[optind];

	snprintf(d.topic_state, sizeof(d.topic_state), "%s/%s/state", base,
		 d.name);
	snprintf(d.topic_req, sizeof(d.topic_req), "%s/%s/req", base, d.name);
	snprintf(d.topic_rsp, sizeof(d.topic_rsp), "%s/%s/rsp", base, d.name);

	/*
	 * A client that goes away mid-publish must not take bridged with it.
	 * sigaction(), as nolibc-extensions has no signal().
	 */
	sigaction(SIGPIPE, &(struct sigaction){ .sa_handler = SIG_IGN }, NULL);

	housekeep(&d, &next_scan);

	ret = broker_connect(&d);
	if (ret == -SMOLMQTT_ERR_BADADDR ||
	    (ret && broker_reconnect(&d, &next_scan)))
		return 1;

	printf("bridged %s on %s: %s, %u adapters\n", d.name, d.broker,
	       d.topic_req, d.n_adapters);
	fflush(stdout);

	pfd.events = POLLIN;
	for (;;) {
		long ping_sent = 0, last_ping = now_s();
		bool lost = false;

		pfd.fd = d.m.fd;

		while (!lost) {
			long now = now_s();

			if (ping_sent && now - ping_sent >= SMOLMQTT_KEEPALIVE) {
				error("the broker has not answered for %d s\n",
				      SMOLMQTT_KEEPALIVE);
				lost = true;
				break;
			}
			if (!ping_sent && now - last_ping >= SMOLMQTT_KEEPALIVE) {
				if (__smolmqtt_ping_req(&d.m)) {
					lost = true;
					break;
				}
				ping_sent = last_ping = now;
			}

			/* Once a second, to reap and rescan */
			pfd.revents = 0;
			if (poll(&pfd, 1, 1000) < 0 && errno != EINTR) {
				error("poll failed: %d\n", errno);
				return 1;
			}
			if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
				lost = true;
				break;
			}
			if (pfd.revents & POLLIN) {
				if (smolmqtt_poll(&d.m, on_request, &d)) {
					lost = true;
					break;
				}
				ping_sent = 0;
			}

			housekeep(&d, &next_scan);
			if (publish_state(&d, false)) {
				lost = true;
				break;
			}
		}

		error("lost the broker\n");
		close(d.m.fd);
		d.m.fd = -1;
		if (broker_reconnect(&d, &next_scan))
			return 1;
		printf("connected to %s again\n", d.broker);
		fflush(stdout);
	}
}
