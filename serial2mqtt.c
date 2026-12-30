/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Bridge a serial port to MQTT: bytes read from the port are published to
 * <topic>/rx, and messages on <topic>/tx are written to the port.
 *
 *	serial2mqtt [-b baud] [-c 8N1] [-f none|dtr] [-m ascii|data]
 *		[-d ms] [-e] <serial> <broker_ip> <topic>
 *
 * ascii mode passes the bytes through as-is; data mode base64-encodes each
 * way, so arbitrary binary survives.
 *
 * -d paces the way to the port: one character, then that many milliseconds.
 * -e echoes the traffic, a line a chunk, in ascii mode.
 *
 * The broker connection has a keepalive and is remade when it goes. A bridge
 * is a long-lived thing on a bench whose broker gets restarted, and a
 * connection that dies without a FIN (the broker's host rebooted, a NAT
 * forgot it) used to leave this sitting in poll() for ever, looking healthy
 * and passing nothing. Now it pings every SMOLMQTT_KEEPALIVE seconds; a ping
 * that a whole window passes without anything at all coming back from the
 * broker means the broker is gone, and so does any error on the socket.
 * Either way the serial port stays open and the broker is connected to again
 * until it answers -- so a bridge started by hand, with nothing to restart
 * it, comes back too.
 */
#ifndef SMOLMQTT_KEEPALIVE
#define SMOLMQTT_KEEPALIVE	30
#endif
#include "smolmqtt.h"
#include "base64.h"

#ifndef NOLIBC
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <getopt.h>
#include <fcntl.h>
#include <time.h>
#include <poll.h>
#include <time.h>
#include <sys/ioctl.h>
#endif

#include <asm/termbits.h>

#include "config.h"
#include "inc/printing.h"
#include "inc/numbers.h"
#include "inc/io.h"

/*
 * How long to wait for the serial device to turn up. Started at boot this
 * races the USB host controller: an init spawns its background programs as
 * soon as it has a root, and the converters are still being enumerated, so
 * /dev/ttyUSB* does not exist for the first second or two. Exiting instead of
 * waiting was costing the whole boot - an init that will not respawn
 * something which died inside a second is right to refuse, so the waiting
 * belongs here.
 *
 * Fifteen seconds, then give up loudly so a converter that really is unplugged
 * is reported rather than waited on for ever; being past an init's one second
 * floor, that exit gets restarted and tried again.
 */
#define SERIAL_WAIT_TRIES	150
#define SERIAL_WAIT_STEP_MS	100

#define USAGE	"usage: %s [-b baud] [-c 8N1] [-f none|dtr] [-m ascii|data] " \
		"[-d ms] [-e] <serial> <broker_ip> <topic>\n"

#define BUF_SZ	512

/* Between attempts to reach the broker again: doubling up to the ceiling. */
#define RECONNECT_MIN_S		1
#define RECONNECT_MAX_S		30

/* Linux termios has no DTR/DSR flow control, so it is done by hand below.
 * <sys/ioctl.h> defines these, but the nolibc build does not get it.
 */
#ifndef TIOCM_DTR
#define TIOCM_DTR	0x002
#endif
#ifndef TIOCM_RTS
#define TIOCM_RTS	0x004
#endif
#ifndef TIOCM_DSR
#define TIOCM_DSR	0x100
#endif

/* Longest to wait on a write before giving up on it. */
#define DSR_WAIT_MS	1000

/* Bytes between DSR checks. Devices tolerate a few more after holdoff. */
#define DSR_CHUNK	8

enum mode { MODE_ASCII, MODE_DATA };
enum flow { FLOW_NONE, FLOW_DTR };

static int serial_open(const char *dev, int baud, int databits, char parity,
		       int stopbits, enum flow flow)
{
	struct termios2 tio;
	int fd;

	fd = open(dev, O_RDWR | O_NOCTTY);
	if (fd < 0)
		return -1;

	if (ioctl(fd, TCGETS2, &tio)) {
		close(fd);
		return -1;
	}

	/* raw: no input/output/line processing */
	tio.c_iflag = 0;
	tio.c_oflag = 0;
	tio.c_lflag = 0;
	tio.c_cflag = CREAD | CLOCAL;

	tio.c_cflag |= databits == 5 ? CS5 : databits == 6 ? CS6 :
		       databits == 7 ? CS7 : CS8;
	if (parity == 'E')
		tio.c_cflag |= PARENB;
	else if (parity == 'O')
		tio.c_cflag |= PARENB | PARODD;
	if (stopbits == 2)
		tio.c_cflag |= CSTOPB;

	/* BOTHER lets us set an arbitrary baud in c_ispeed/c_ospeed */
	tio.c_cflag |= BOTHER;
	tio.c_ispeed = baud;
	tio.c_ospeed = baud;

	tio.c_cc[VMIN] = 1;
	tio.c_cc[VTIME] = 0;

	if (ioctl(fd, TCSETS2, &tio)) {
		close(fd);
		return -1;
	}

	if (flow == FLOW_DTR) {
		int bits = TIOCM_DTR | TIOCM_RTS;

		/* Not fatal: the kernel raises these on open anyway, and a
		 * pty has no modem lines to raise.
		 */
		if (ioctl(fd, TIOCMBIS, &bits))
			error("cannot assert DTR/RTS on %s\n", dev);
	}

	return fd;
}

/* With a null modem the far end's DTR arrives on our DSR, and it drops the
 * line to hold us off.
 */
static int dsr_ready(int fd)
{
	int status;

	if (ioctl(fd, TIOCMGET, &status))
		return 1;	/* cannot tell, so do not wedge the bridge */

	return !!(status & TIOCM_DSR);
}

static int wait_for_dsr(int fd)
{
	int waited;

	for (waited = 0; waited < DSR_WAIT_MS; waited++) {
		if (dsr_ready(fd))
			return 0;
		poll(NULL, 0, 1);
	}

	return -1;
}

/* A character then a pause, the DSR wait still comes before each one */
static int write_paced(int fd, const uint8_t *buf, uint32_t len,
		       enum flow flow, unsigned int pace_ms)
{
	struct timespec ts = {
		.tv_sec = pace_ms / 1000,
		.tv_nsec = (pace_ms % 1000) * 1000000,
	};

	while (len--) {
		if (flow == FLOW_DTR && wait_for_dsr(fd))
			return -1;
		if (write_full(fd, buf++, 1))
			return -1;
		nanosleep(&ts, NULL);
	}

	return 0;
}

static int write_all(int fd, const uint8_t *buf, uint32_t len, enum flow flow,
		     unsigned int pace_ms)
{
	if (pace_ms)
		return write_paced(fd, buf, len, flow, pace_ms);

	if (flow != FLOW_DTR)
		return write_full(fd, buf, len);

	/* A few bytes at a time, each lot once the far end says it is ready */
	while (len) {
		uint32_t n = len > DSR_CHUNK ? DSR_CHUNK : len;

		if (wait_for_dsr(fd) || write_full(fd, buf, n))
			return -1;
		buf += n;
		len -= n;
	}

	return 0;
}

struct bridge {
	int serial_fd;
	enum mode mode;
	enum flow flow;
	unsigned int pace_ms;
	bool echo;
};

/*
 * A line a chunk, the direction first and the bytes readable: line ends and
 * tabs as C escapes, anything else that is not printable as \xNN.
 */
static void echo(const char *dir, const uint8_t *buf, uint32_t len)
{
	fputs(dir, stdout);

	while (len--) {
		uint8_t c = *buf++;

		switch (c) {
		case '\n':
			fputs("\\n", stdout);
			break;
		case '\r':
			fputs("\\r", stdout);
			break;
		case '\t':
			fputs("\\t", stdout);
			break;
		case '\\':
			fputs("\\\\", stdout);
			break;
		default:
			if (c >= 0x20 && c < 0x7f)
				putchar(c);
			else
				printf("\\x%02x", c);
		}
	}

	putchar('\n');
	fflush(stdout);
}

/* MQTT -> serial */
static void on_mqtt(struct smolmqtt *m, const struct smolmqtt_message *msg,
		    void *priv)
{
	struct bridge *b = priv;

	(void) m;

	if (b->mode == MODE_DATA) {
		uint8_t out[BUF_SZ];
		uint32_t n = b64_decode(msg->payload, msg->payload_len, out);

		if (write_all(b->serial_fd, out, n, b->flow, b->pace_ms))
			error("write failed\n");
	} else {
		if (b->echo)
			echo("tx: ", msg->payload, msg->payload_len);
		if (write_all(b->serial_fd, msg->payload, msg->payload_len,
			      b->flow, b->pace_ms))
			error("write failed\n");
	}
}

static long now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long) ts.tv_sec;
}

/* serial -> MQTT, as the mode says */
static int publish_rx(struct smolmqtt *m, struct bridge *b, const char *topic,
		      const uint8_t *buf, uint32_t n)
{
	if (b->mode == MODE_DATA) {
		char enc[BUF_SZ * 4 / 3 + 4];
		uint32_t el = b64_encode(buf, n, enc);

		return smolmqtt_publish(m, topic, enc, el, 0, false);
	}

	if (b->echo)
		echo("rx: ", buf, n);
	return smolmqtt_publish(m, topic, buf, n, 0, false);
}

static int broker_connect(struct smolmqtt *m, const char *broker,
			  const char *clientid, const char *topic_tx)
{
	int ret;

	ret = smolmqtt_connect(m, broker, 1883, clientid);
	if (ret) {
		error("connect failed: %d\n", ret);
		return ret;
	}

	ret = smolmqtt_subscribe(m, topic_tx, 0);
	if (ret) {
		error("subscribe failed: %d\n", ret);
		smolmqtt_disconnect(m);
		return ret;
	}

	return 0;
}

/*
 * Until it answers, waiting longer each time. Only a broker address that
 * cannot be parsed gives up: everything else may be a broker that is
 * restarting.
 */
static int broker_reconnect(struct smolmqtt *m, const char *broker,
			    const char *clientid, const char *topic_tx)
{
	unsigned int wait = RECONNECT_MIN_S;

	for (;;) {
		int ret;

		nanosleep(&(struct timespec){ wait, 0 }, NULL);
		ret = broker_connect(m, broker, clientid, topic_tx);
		if (!ret)
			return 0;
		if (ret == -SMOLMQTT_ERR_BADADDR)
			return ret;
		if (m->fd >= 0) {
			close(m->fd);
			m->fd = -1;
		}
		if (wait < RECONNECT_MAX_S)
			wait = wait * 2 > RECONNECT_MAX_S ? RECONNECT_MAX_S :
			       wait * 2;
	}
}

int main(int argc, char **argv, char **envp)
{
	struct bridge b = { .mode = MODE_ASCII };
	struct smolmqtt m = { 0 };
	int baud = 115200, databits = 8, stopbits = 1, pace = 0;
	int i;
	char parity = 'N';
	const char *serial_dev, *broker, *base_topic;
	char topic_rx[128], topic_tx[128], clientid[64];
	struct pollfd fds[2];
	long ping_sent, last_ping;
	int ret, opt;

	(void)envp;

	while ((opt = getopt(argc, argv, "b:c:d:ef:m:")) != -1) {
		switch (opt) {
		case 'b':
			if (!parse_int_range(optarg, 10, 1, 4000000, &baud)) {
				error("not a baud rate: %s\n", optarg);
				return 1;
			}
			break;
		case 'c':
			if (strlen(optarg) != 3 || optarg[0] < '5' ||
			    optarg[0] > '8' || !strchr("NEO", optarg[1]) ||
			    (optarg[2] != '1' && optarg[2] != '2')) {
				error("not a framing: %s (e.g. 8N1)\n", optarg);
				return 1;
			}
			databits = optarg[0] - '0';
			parity = optarg[1];
			stopbits = optarg[2] - '0';
			break;
		case 'd':
			if (!parse_int_range(optarg, 10, 0, 10000, &pace)) {
				error("not a delay in ms: %s\n", optarg);
				return 1;
			}
			b.pace_ms = pace;
			break;
		case 'e':
			b.echo = true;
			break;
		case 'f':
			b.flow = optarg[0] == 'd' ? FLOW_DTR : FLOW_NONE;
			break;
		case 'm':
			b.mode = optarg[0] == 'd' ? MODE_DATA : MODE_ASCII;
			break;
		default:
			usage(USAGE, argv[0]);
			return 1;
		}
	}

	if (argc - optind != 3) {
		usage(USAGE, argv[0]);
		return 1;
	}
	if (b.echo && b.mode == MODE_DATA) {
		error("-e is for ascii mode\n");
		return 1;
	}
	serial_dev = argv[optind];
	broker = argv[optind + 1];
	base_topic = argv[optind + 2];

	snprintf(topic_rx, sizeof(topic_rx), "%s/rx", base_topic);
	snprintf(topic_tx, sizeof(topic_tx), "%s/tx", base_topic);
	snprintf(clientid, sizeof(clientid), "serial2mqtt-%d", (int) getpid());

	for (i = 0; ; i++) {
		b.serial_fd = serial_open(serial_dev, baud, databits, parity,
					  stopbits, b.flow);
		if (b.serial_fd >= 0)
			break;
		if (i >= SERIAL_WAIT_TRIES) {
			error("failed to open %s\n", serial_dev);
			return 1;
		}
		if (i == 0)
			printf("waiting for %s...\n", serial_dev);
		nanosleep(&(struct timespec){ 0,
			  SERIAL_WAIT_STEP_MS * 1000000L }, NULL);
	}

	/* At boot the network may not be up yet: wait for it as for a restart */
	m.fd = -1;
	ret = broker_connect(&m, broker, clientid, topic_tx);
	if (ret == -SMOLMQTT_ERR_BADADDR ||
	    (ret && broker_reconnect(&m, broker, clientid, topic_tx)))
		return 1;

	printf("bridging %s <-> %s (rx=%s tx=%s, %s mode, %s flow control",
	       serial_dev, broker, topic_rx, topic_tx,
	       b.mode == MODE_DATA ? "data" : "ascii",
	       b.flow == FLOW_DTR ? "dtr/dsr" : "no");
	if (b.pace_ms)
		printf(", %u ms a character", b.pace_ms);
	printf(", keepalive %d s)\n", SMOLMQTT_KEEPALIVE);
	fflush(stdout);

	fds[0].fd = b.serial_fd;
	fds[0].events = POLLIN;
	fds[1].events = POLLIN;

	for (;;) {
		bool lost = false;

		fds[1].fd = m.fd;
		ping_sent = 0;
		last_ping = now_s();

		for (;;) {
			long now = now_s(), due, timeout;

			/*
			 * A ping every window; the broker has to show it is
			 * there -- any packet at all -- within a window of one.
			 */
			if (ping_sent && now - ping_sent >= SMOLMQTT_KEEPALIVE) {
				error("the broker has not answered for %d s\n",
				      SMOLMQTT_KEEPALIVE);
				lost = true;
				break;
			}
			if (!ping_sent && now - last_ping >= SMOLMQTT_KEEPALIVE) {
				if (__smolmqtt_ping_req(&m)) {
					error("cannot ping the broker\n");
					lost = true;
					break;
				}
				ping_sent = last_ping = now;
			}
			due = (ping_sent ? ping_sent : last_ping) +
			      SMOLMQTT_KEEPALIVE;
			timeout = due > now ? (due - now) * 1000 : 0;

			fds[0].revents = fds[1].revents = 0;

			if (poll(fds, 2, (int) timeout) < 0) {
				if (errno == EINTR)
					continue;
				error("poll failed: %d\n", errno);
				goto out;
			}

			/*
			 * A converter that is unplugged hangs the tty up: poll()
			 * says so at once and for ever, and read() has nothing.
			 * Without this the loop spins on it, so leave and let
			 * the init start a fresh one that waits for the device
			 * to come back.
			 */
			if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
				error("%s went away\n", serial_dev);
				goto out;
			}

			if (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
				error("lost the broker\n");
				lost = true;
				break;
			}

			/* serial -> MQTT */
			if (fds[0].revents & POLLIN) {
				uint8_t buf[BUF_SZ];
				ssize_t n = read(b.serial_fd, buf, sizeof(buf));

				if (n == 0 || (n < 0 && errno != EINTR &&
					       errno != EAGAIN)) {
					error("read from %s failed: %d\n",
					      serial_dev, n ? errno : 0);
					goto out;
				}

				if (n > 0 && publish_rx(&m, &b, topic_rx, buf,
							(uint32_t) n)) {
					error("lost the broker\n");
					lost = true;
					break;
				}
			}

			/* MQTT -> serial; anything from it answers the ping */
			if (fds[1].revents & POLLIN) {
				if (smolmqtt_poll(&m, on_mqtt, &b)) {
					error("lost the broker\n");
					lost = true;
					break;
				}
				ping_sent = 0;
			}
		}

		if (!lost)
			break;

		/* Keep the port, drop the connection, and get it back. */
		close(m.fd);
		m.fd = -1;
		if (broker_reconnect(&m, broker, clientid, topic_tx))
			break;
		printf("connected to %s again\n", broker);
		fflush(stdout);
	}

out:
	smolmqtt_disconnect(&m);
	close(b.serial_fd);
	return 1;
}
