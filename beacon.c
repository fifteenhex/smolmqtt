/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Say "I am here" on MQTT: every <interval> seconds a small JSON document
 * goes to <topic>, retained, saying who this host is and how to reach it.
 *
 *	beacon [-i <seconds>] [-n <name>] <broker_ip> <topic>
 *
 *	{"name":"clie1","machine":"sh4","ipv4":"192.168.3.7","uptime":1234,
 *	 "interval":60,"seq":17}
 *
 * <topic> is published to as given. The name is in the document rather than
 * in the topic, so a bench whose topics are <board>/<thing> can have
 * "usl5p/beacon" beside "usl5p/serial" instead of a tree that repeats the
 * host's name in both halves.
 *
 * <name> is the hostname unless -n says otherwise. "ipv4" is the address
 * this host reached the broker from, so it is the one others on the same
 * network can use. A watcher that has seen nothing for a couple of
 * intervals can take the host to be gone, and "uptime" going backwards is
 * a reboot. Losing the broker is retried every interval, so this can be
 * started at boot and left alone.
 *
 * The retained beacon is taken off the broker when this goes: the
 * connection's Last Will is an empty retained message on <topic>, and it
 * declares a keepalive of one interval, which the publishes keep up, so a
 * host that loses power or its network is dropped by the broker after an
 * interval and a half and its beacon cleared, as is one whose beacon is
 * killed. A retained beacon is therefore a host that is there.
 */
#include "smolmqtt.h"

#ifndef NOLIBC
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <getopt.h>
#include <signal.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#endif

#include "config.h"
#include "inc/printing.h"
#include "inc/numbers.h"
#include "inc/strings.h"
#include "inc/net.h"
#include "inc/signals.h"

#define USAGE	"usage: %s [-i <seconds>] [-n <name>] <broker_ip> <topic>\n"

#define DEFAULT_INTERVAL	60
#define TOPIC_SZ		128
/* A utsname field, every character escaped, in quotes */
#define JSON_STR_SZ		(65 * 2 + 3)

#ifdef NOLIBC
/* nolibc has no getsockname() yet */
static int getsockname(int fd, struct sockaddr *addr, socklen_t *len)
{
	return __sysret(__nolibc_syscall3(__NR_getsockname, fd, addr, len));
}
#endif

struct beacon {
	struct smolmqtt *m;
	char topic[TOPIC_SZ];
	char name[JSON_STR_SZ];
	char machine[JSON_STR_SZ];
	char ipv4[INET_ADDRSTRLEN];
	unsigned int interval;
	unsigned int seq;
};

/* A JSON string: quotes and backslashes escaped, control characters out */
static bool json_str(char *out, size_t len, const char *s)
{
	size_t end = len - 2;	/* the closing quote and the NUL */
	size_t n = 0;

	if (len < 3)
		return false;

	out[n++] = '"';

	for (; *s; s++) {
		unsigned char c = *s;

		if (c < 0x20)
			continue;

		if (c == '"' || c == '\\') {
			if (n >= end)
				return false;
			out[n++] = '\\';
		}

		if (n >= end)
			return false;
		out[n++] = c;
	}

	out[n++] = '"';
	out[n] = '\0';

	return true;
}

/* It goes in a topic, so none of MQTT's special characters */
static bool valid_name(const char *name)
{
	return *name && !strchr(name, '/') && !strchr(name, '+') &&
	       !strchr(name, '#');
}

/* The address of our end of the connection to the broker */
static int local_address(struct beacon *b)
{
	struct sockaddr_in addr;
	socklen_t len = sizeof(addr);

	if (getsockname(b->m->fd, (struct sockaddr *) &addr, &len)) {
		error("getsockname failed: %d\n", errno);
		return -1;
	}

	inet_ntop(AF_INET, &addr.sin_addr, b->ipv4, sizeof(b->ipv4));

	return 0;
}

/*
 * The publish blocks for the PUBACK, so a broker that went without a FIN
 * must not hang it for good.
 */
static int socket_timeouts(int fd, unsigned int secs)
{
	struct timeval tv = { .tv_sec = secs };

	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) ||
	    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv))) {
		error("Failed to set socket timeouts: %d\n", errno);
		return -1;
	}

	return 0;
}

static int publish_beacon(struct beacon *b)
{
	struct timespec up = { 0 };
	char payload[256];
	int ret;

	clock_gettime(CLOCK_BOOTTIME, &up);

	if (!str_format(payload,
			"{\"name\":%s,\"machine\":%s,\"ipv4\":\"%s\","
			"\"uptime\":%lu,\"interval\":%u,\"seq\":%u}",
			b->name, b->machine, b->ipv4,
			(unsigned long) up.tv_sec, b->interval, b->seq)) {
		error("Payload is too long\n");
		return -1;
	}

	ret = smolmqtt_publish(b->m, b->topic, payload, strlen(payload), 1,
			       true);
	if (ret)
		error("Publish failed: %d\n", ret);
	else
		b->seq++;

	return ret;
}

int main(int argc, char **argv, char **envp)
{
	struct beacon b = { .interval = DEFAULT_INTERVAL };
	struct smolmqtt m = { .fd = -1 };
	struct smolmqtt_will will = { .qos = 1, .retain = true };
	struct utsname u = { 0 };
	const char *name = NULL;
	const char *broker;
	char clientid[64];
	int interval;
	int ret;
	int opt;

	(void) envp;

	while ((opt = getopt(argc, argv, "i:n:")) != -1) {
		switch (opt) {
		case 'i':
			if (!parse_int_range(optarg, 10, 1, 86400, &interval)) {
				error("Not an interval: %s\n", optarg);
				return 1;
			}
			b.interval = interval;
			break;
		case 'n':
			name = optarg;
			break;
		default:
			usage(USAGE, argv[0]);
			return 1;
		}
	}

	if (argc - optind != 2) {
		usage(USAGE, argv[0]);
		return 1;
	}
	broker = argv[optind];
	b.m = &m;

	if (uname(&u)) {
		error("uname failed: %d\n", errno);
		return 1;
	}
	if (!name)
		name = u.nodename;

	if (!valid_name(name)) {
		error("Not a name: '%s'\n", name);
		return 1;
	}

	if (!str_format(b.topic, "%s", argv[optind + 1])) {
		error("Topic is too long\n");
		return 1;
	}

	if (!json_str(b.name, sizeof(b.name), name) ||
	    !json_str(b.machine, sizeof(b.machine), u.machine)) {
		error("Name is too long\n");
		return 1;
	}

	snprintf(clientid, sizeof(clientid), "beacon-%d", (int) getpid());

	will.topic = b.topic;
	/* A keepalive is 16 bits; past that, only a clean loss clears it */
	m.keepalive = b.interval <= 0xffff ? (uint16_t) b.interval : 0;

	/* A write to a broker that has gone is an error, not the end */
	signal_catch(SIGPIPE, SIG_IGN, 0);

	for (;;) {
		ret = smolmqtt_connect_will(&m, broker, 1883, clientid, &will);
		if (ret) {
			error("connect failed: %d, retrying in %us\n", ret,
			      b.interval);
			sleep(b.interval);
			continue;
		}

		if (socket_timeouts(m.fd, b.interval) || local_address(&b))
			return 1;

		printf("beaconing on %s from %s every %us\n", b.topic, b.ipv4,
		       b.interval);

		while (!publish_beacon(&b))
			sleep(b.interval);

		/* The address may be different once the network is back */
		error("reconnecting in %us\n", b.interval);
		smolmqtt_disconnect(&m);
		sleep(b.interval);
	}
}
