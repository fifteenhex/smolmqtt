/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Talk to bridged, the serial bridge providers.
 *
 *	bridgectl [-t base] [-w seconds] <broker_ip> list
 *	bridgectl ... <broker_ip> query <provider>
 *	bridgectl ... <broker_ip> up <provider> <adapter> <topic> [baud [pace]]
 *	bridgectl ... <broker_ip> down <provider> <topic>
 *
 * list prints every provider's retained state; the rest send a request and
 * print the reply. <adapter> is usb:<path>, serial:<serial> or tty:<name>.
 * pace is milliseconds after each character to the port (serial2mqtt -d),
 * for a board with no flow control; 0 or left out is none.
 * Exits 0 when the provider said OK.
 */
#define SMOLMQTT_RXBUF_SZ	4096
#include "smolmqtt.h"

#ifndef NOLIBC
#include <getopt.h>
#include <poll.h>
#endif

#include "inc/numbers.h"

#include "nanopb/pb_decode.h"
#include "nanopb/pb_encode.h"
#include "bridge.pb.h"

#define USAGE	"usage: %s [-t base] [-w seconds] <broker_ip> list | " \
		"query <provider> | up <provider> <adapter> <topic> [baud [pace]] | " \
		"down <provider> <topic>\n"

struct ctx {
	uint32_t id;
	bool done;
	int ret;
	unsigned int seen;
};

static long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static const char *status_name(bridgectl_BridgeStatus s)
{
	switch (s) {
	case bridgectl_BridgeStatus_BRIDGE_RUNNING:
		return "running";
	case bridgectl_BridgeStatus_BRIDGE_NO_ADAPTER:
		return "no adapter";
	case bridgectl_BridgeStatus_BRIDGE_RESTARTING:
		return "restarting";
	default:
		return "?";
	}
}

static const char *result_name(bridgectl_Result r)
{
	switch (r) {
	case bridgectl_Result_RESULT_OK:
		return "ok";
	case bridgectl_Result_RESULT_BAD_REQUEST:
		return "bad request";
	case bridgectl_Result_RESULT_BUSY:
		return "busy";
	case bridgectl_Result_RESULT_NOT_FOUND:
		return "not found";
	case bridgectl_Result_RESULT_FULL:
		return "full";
	case bridgectl_Result_RESULT_VERSION:
		return "version mismatch";
	default:
		return "?";
	}
}

static void print_state(const bridgectl_State *st)
{
	pb_size_t i;

	printf("%s: up %us, state #%u, %u adapters, %u bridges\n", st->name,
	       (unsigned int) st->uptime, (unsigned int) st->seq,
	       (unsigned int) st->adapters_count,
	       (unsigned int) st->bridges_count);
	for (i = 0; i < st->adapters_count; i++) {
		const bridgectl_Adapter *a = &st->adapters[i];

		printf("  %-8s usb:%-8s %04x:%04x serial:%-12s %s / %s (%s)\n",
		       a->tty, a->usb_path[0] ? a->usb_path : "-",
		       (unsigned int) a->vid, (unsigned int) a->pid,
		       a->serial[0] ? a->serial : "-", a->manufacturer,
		       a->product, a->driver);
	}
	for (i = 0; i < st->bridges_count; i++) {
		const bridgectl_Bridge *b = &st->bridges[i];

		printf("  bridge %s <- %s (%s) %u baud: %s", b->topic,
		       b->adapter, b->tty[0] ? b->tty : "-",
		       (unsigned int) b->baud, status_name(b->status));
		if (b->pid)
			printf(", pid %d", (int) b->pid);
		if (b->pace_ms)
			printf(", %u ms a character", (unsigned int) b->pace_ms);
		printf(", started %u times", (unsigned int) b->starts);
		if (b->last_exit)
			printf(", last exit 0x%x", (unsigned int) b->last_exit);
		printf("\n");
	}
	fflush(stdout);
}

static void on_state(struct smolmqtt *m, const struct smolmqtt_message *msg,
		     void *priv)
{
	static bridgectl_State st;
	struct ctx *c = priv;
	pb_decode_ctx_t s;

	(void) m;

	/* An empty retained message is a cleared one */
	if (!msg->payload_len)
		return;
	memset(&st, 0, sizeof(st));
	pb_init_decode_ctx_for_buffer(&s, msg->payload,
				      (pb_size_t) msg->payload_len);
	if (!pb_decode(&s, bridgectl_State_fields, &st)) {
		error("%.*s: cannot decode: %s\n", msg->topic_len, msg->topic,
		      PB_GET_ERROR(&s));
		return;
	}
	print_state(&st);
	c->seen++;
}

static void on_reply(struct smolmqtt *m, const struct smolmqtt_message *msg,
		     void *priv)
{
	static bridgectl_Reply rep;
	struct ctx *c = priv;
	pb_decode_ctx_t s;

	(void) m;

	memset(&rep, 0, sizeof(rep));
	pb_init_decode_ctx_for_buffer(&s, msg->payload,
				      (pb_size_t) msg->payload_len);
	if (!pb_decode(&s, bridgectl_Reply_fields, &rep)) {
		error("cannot decode the reply: %s\n", PB_GET_ERROR(&s));
		return;
	}
	if (rep.id != c->id)
		return;

	printf("%s%s%s\n", result_name(rep.result), rep.message[0] ? ": " : "",
	       rep.message);
	if (rep.has_state)
		print_state(&rep.state);
	c->done = true;
	c->ret = rep.result == bridgectl_Result_RESULT_OK ? 0 : 1;
}

/* Hand everything that arrives to cb until done or the time is up */
static int wait_for(struct smolmqtt *m, smolmqtt_message_cb cb,
		    struct ctx *c, long ms)
{
	long until = now_ms() + ms;
	struct pollfd pfd = { .fd = m->fd, .events = POLLIN };

	while (!c->done) {
		long left = until - now_ms();
		int n;

		if (left <= 0)
			return 0;
		n = poll(&pfd, 1, (int) left);
		if (n < 0 && errno != EINTR)
			return -1;
		if (n > 0 && smolmqtt_poll(m, cb, c))
			return -1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	static bridgectl_Request req;
	static uint8_t buf[bridgectl_Request_size];
	struct smolmqtt m = { .fd = -1 };
	struct ctx c = { 0 };
	const char *base = "clank/bridges", *broker, *op, *prov;
	char topic[160], clientid[48];
	int wait_s = 5, opt, nargs;
	pb_encode_ctx_t s;

	while ((opt = getopt(argc, argv, "t:w:")) != -1) {
		switch (opt) {
		case 't':
			base = optarg;
			break;
		case 'w':
			if (!parse_int_range(optarg, 10, 1, 3600, &wait_s)) {
				error("not a number of seconds: %s\n", optarg);
				return 1;
			}
			break;
		default:
			usage(USAGE, argv[0]);
			return 1;
		}
	}
	nargs = argc - optind;
	if (nargs < 2) {
		usage(USAGE, argv[0]);
		return 1;
	}
	broker = argv[optind];
	op = argv[optind + 1];
	prov = nargs > 2 ? argv[optind + 2] : NULL;

	memset(&req, 0, sizeof(req));
	req.version = bridgectl_Version_VERSION_CURRENT;
	if (!strcmp(op, "list") && nargs == 2) {
		/* nothing to send */
	} else if (!strcmp(op, "query") && nargs == 3) {
		req.which_op = bridgectl_Request_query_tag;
	} else if (!strcmp(op, "up") && nargs >= 5 && nargs <= 7) {
		int baud = 0, pace = 0;

		req.which_op = bridgectl_Request_up_tag;
		snprintf(req.op.up.adapter, sizeof(req.op.up.adapter), "%s",
			 argv[optind + 3]);
		snprintf(req.op.up.topic, sizeof(req.op.up.topic), "%s",
			 argv[optind + 4]);
		if (nargs >= 6 &&
		    !parse_int_range(argv[optind + 5], 10, 1, 4000000, &baud)) {
			error("not a baud rate: %s\n", argv[optind + 5]);
			return 1;
		}
		req.op.up.baud = (uint32_t) baud;
		if (nargs == 7 &&
		    !parse_int_range(argv[optind + 6], 10, 0, 10000, &pace)) {
			error("not a pacing in ms (0 to 10000): %s\n",
			      argv[optind + 6]);
			return 1;
		}
		req.op.up.pace_ms = (uint32_t) pace;
	} else if (!strcmp(op, "down") && nargs == 4) {
		req.which_op = bridgectl_Request_down_tag;
		snprintf(req.op.down.topic, sizeof(req.op.down.topic), "%s",
			 argv[optind + 3]);
	} else {
		usage(USAGE, argv[0]);
		return 1;
	}

	snprintf(clientid, sizeof(clientid), "bridgectl-%d", (int) getpid());
	if (smolmqtt_connect(&m, broker, 1883, clientid)) {
		error("cannot reach the broker at %s\n", broker);
		return 1;
	}

	if (!prov) {
		snprintf(topic, sizeof(topic), "%s/+/state", base);
		if (smolmqtt_subscribe(&m, topic, 0) ||
		    wait_for(&m, on_state, &c, (long) wait_s * 1000)) {
			error("lost the broker\n");
			return 1;
		}
		if (!c.seen)
			printf("no providers on %s\n", topic);
		smolmqtt_disconnect(&m);
		return 0;
	}

	/* A reply topic of our own, so two clients do not see each other's */
	if (snprintf(req.reply_to, sizeof(req.reply_to), "%s/%s/rsp/%s", base,
		     prov, clientid) >= (int) sizeof(req.reply_to)) {
		error("%s/%s is too long a topic\n", base, prov);
		return 1;
	}
	req.id = c.id = (uint32_t) getpid();
	if (smolmqtt_subscribe(&m, req.reply_to, 0)) {
		error("cannot subscribe to %s\n", req.reply_to);
		return 1;
	}

	pb_init_encode_ctx_for_buffer(&s, buf, sizeof(buf));
	if (!pb_encode(&s, bridgectl_Request_fields, &req)) {
		error("encode failed: %s\n", PB_GET_ERROR(&s));
		return 1;
	}
	snprintf(topic, sizeof(topic), "%s/%s/req", base, prov);
	c.ret = 1;
	if (smolmqtt_publish(&m, topic, buf, (uint32_t) s.bytes_written, 0,
			     false) ||
	    wait_for(&m, on_reply, &c, (long) wait_s * 1000)) {
		error("lost the broker\n");
		return 1;
	}
	if (!c.done)
		error("no reply from %s in %d s\n", prov, wait_s);

	smolmqtt_disconnect(&m);
	return c.ret;
}
