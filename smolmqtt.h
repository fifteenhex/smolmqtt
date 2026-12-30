// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef _SMOLMQTT_H
#define _SMOLMQTT_H

#ifndef NOLIBC
/*
 * nolibc hands all of this over with one -include, so the libc build is
 * where it has to be asked for -- including the pieces smolutils' helpers
 * expect to be there already.
 */
#include <ctype.h>
#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#endif

#include "config.h"
#include "inc/printing.h"
#include "inc/io.h"
#include "inc/net.h"
#include "inc/unaligned.h"

/*
 * A tiny single-header MQTT 3.1.1 client.
 *
 *	struct smolmqtt m = { 0 };
 *	smolmqtt_connect(&m, "192.168.3.2", 1883, "clientid");
 *	smolmqtt_publish(&m, "topic", "hi", 2, 0, false);
 *	smolmqtt_subscribe(&m, "topic", 0);
 *	smolmqtt_poll(&m, callback, priv);
 *
 * CONNECT (with a Last Will if asked: smolmqtt_connect_will()), PUBLISH
 * (QoS 0/1), SUBSCRIBE, PINGREQ, DISCONNECT. No auth, no TLS, no QoS 2. The
 * broker is an IPv4 dotted-quad, so no DNS.
 *
 * Everything is static inline; include it in one translation unit. The I/O
 * loops, the byte order and the address parsing are smolutils' (inc/io.h,
 * inc/unaligned.h, inc/net.h), so a checkout of that has to be on the include
 * path. Define VERBOSE before this for a line per packet.
 *
 * KEEPALIVE, opt in. By default there is none: the CONNECT says zero and
 * nothing ever asks the broker whether it is still there, so a broker that
 * goes without a FIN -- powered off, a cable out, a firewall that starts
 * dropping -- leaves a blocking read waiting for ever. Define
 * SMOLMQTT_KEEPALIVE to a number of seconds before including this:
 *
 *	#define SMOLMQTT_KEEPALIVE 30
 *	#include "smolmqtt.h"
 *
 * Then the CONNECT declares that keepalive, the socket gets a receive and a
 * send timeout of the same, and a read that waits a whole window with
 * nothing arriving sends a PINGREQ rather than carrying on waiting, as does
 * a read a window after the last thing sent (the broker counts what it
 * receives, so a client that only listens has to say something). If the
 * next window passes with no answer either, the call fails with
 * -SMOLMQTT_ERR_IO. A dead broker is noticed in two windows instead of
 * never, and an idle one costs two packets a window.
 *
 * The send timeout is the same window, so the keepalive has to be longer
 * than the slowest write this will ever make; a window a write cannot finish
 * inside looks exactly like a dead broker.
 *
 * Two things follow from where the ping is sent. A program that spends a
 * long time not reading (beacon, between publishes) is not pinging either,
 * and the broker drops a client that has said nothing for one and a half
 * windows -- so publish or smolmqtt_ping() often enough, or leave the
 * keepalive off and do what beacon does. And a PINGRESP can now turn up
 * while something is waiting for a CONNACK, a PUBACK or a SUBACK, so those
 * waits skip it; that part is compiled in either way, because a broker is
 * free to answer a ping whenever it likes.
 */

#ifndef SMOLMQTT_RXBUF_SZ
#define SMOLMQTT_RXBUF_SZ	1024
#endif

/* Error numbers, returned negated */
#define SMOLMQTT_ERR_SOCKET	1
#define SMOLMQTT_ERR_BADADDR	2
#define SMOLMQTT_ERR_CONNECT	3
#define SMOLMQTT_ERR_IO		4
#define SMOLMQTT_ERR_PROTO	5	/* unexpected reply from the broker */
#define SMOLMQTT_ERR_REFUSED	6	/* CONNACK/SUBACK said no */
#define SMOLMQTT_ERR_TOOBIG	7	/* bigger than SMOLMQTT_RXBUF_SZ */

/* Control packet types (top nibble of the fixed header) */
#define SMOLMQTT_PKT_CONNECT	0x10
#define SMOLMQTT_PKT_CONNACK	0x20
#define SMOLMQTT_PKT_PUBLISH	0x30
#define SMOLMQTT_PKT_PUBACK	0x40
#define SMOLMQTT_PKT_SUBSCRIBE	0x80
#define SMOLMQTT_PKT_SUBACK	0x90
#define SMOLMQTT_PKT_PINGREQ	0xC0
#define SMOLMQTT_PKT_PINGRESP	0xD0
#define SMOLMQTT_PKT_DISCONNECT	0xE0

/* PUBLISH flags (low nibble of the fixed header) */
#define SMOLMQTT_PUB_RETAIN	0x01
#define SMOLMQTT_PUB_QOS_SHIFT	1

struct smolmqtt {
	int fd;
	uint16_t next_packet_id;
	long last_tx;		/* SMOLMQTT_KEEPALIVE: when we last sent */
	/*
	 * Without SMOLMQTT_KEEPALIVE: the keepalive the CONNECT declares, 0 for
	 * none. Only declared: nothing here pings, so the program has to send
	 * something every window itself (beacon publishes every interval).
	 */
	uint16_t keepalive;
};

/*
 * Handed to the callback for each incoming PUBLISH. The pointers are into
 * smolmqtt_poll()'s stack buffer, so they die with the call.
 */
struct smolmqtt_message {
	const char *topic;
	uint16_t topic_len;
	const uint8_t *payload;
	uint32_t payload_len;
	uint8_t qos;
	bool retain;
};

typedef void (*smolmqtt_message_cb)(struct smolmqtt *m,
				    const struct smolmqtt_message *msg,
				    void *priv);

#ifdef SMOLMQTT_KEEPALIVE
static inline long __smolmqtt_now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long) ts.tv_sec;
}
#endif

static inline int __smolmqtt_write_all(struct smolmqtt *m, const void *buf,
				       int len)
{
	if (write_full(m->fd, buf, len))
		return -SMOLMQTT_ERR_IO;
#ifdef SMOLMQTT_KEEPALIVE
	m->last_tx = __smolmqtt_now();
#endif
	return 0;
}

#ifdef SMOLMQTT_KEEPALIVE
/* A PINGREQ with nobody waiting for the answer; the read below asks. */
static inline int __smolmqtt_ping_req(struct smolmqtt *m)
{
	uint8_t req[2] = { SMOLMQTT_PKT_PINGREQ, 0x00 };

	return __smolmqtt_write_all(m, req, sizeof(req));
}

/*
 * Exactly len bytes. read_full() cannot be used here: it treats the EAGAIN
 * from the socket timeout as a failure, and a window with nothing in it is
 * not one on its own -- ask the broker whether it is there and give up only
 * if that goes unanswered as well. EINTR is retried, a signal being no
 * evidence about the connection.
 *
 * The keepalive is the broker's as well: it drops a client that has SENT
 * nothing for one and a half windows, however much it is receiving. A
 * client being pushed a long file receives for minutes and says nothing, so
 * a window without sending is a ping too; its PINGRESP is skipped like any
 * other.
 */
static inline int __smolmqtt_read_all(struct smolmqtt *m, void *buf, int len)
{
	uint8_t *p = (uint8_t *) buf;
	int left = len;
	int pinged = 0;

	while (left) {
		int n;

		if (__smolmqtt_now() - m->last_tx >= SMOLMQTT_KEEPALIVE &&
		    __smolmqtt_ping_req(m))
			return -SMOLMQTT_ERR_IO;

		n = (int) read(m->fd, p, (size_t) left);
		if (n > 0) {
			p += n;
			left -= n;
			pinged = 0;
			continue;
		}
		if (n == 0)			/* the broker closed */
			return -SMOLMQTT_ERR_IO;
		if (errno == EINTR)
			continue;
		/* Linux spells EWOULDBLOCK EAGAIN, so one test does both */
		if (errno != EAGAIN)
			return -SMOLMQTT_ERR_IO;
		if (pinged)			/* ping unanswered: it is gone */
			return -SMOLMQTT_ERR_IO;
		if (__smolmqtt_ping_req(m))
			return -SMOLMQTT_ERR_IO;
		pinged = 1;
	}

	return 0;
}

static inline int __smolmqtt_set_timeouts(struct smolmqtt *m)
{
	struct timeval tv = { .tv_sec = SMOLMQTT_KEEPALIVE, .tv_usec = 0 };

	if (setsockopt(m->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) ||
	    setsockopt(m->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)))
		return -SMOLMQTT_ERR_SOCKET;

	return 0;
}
#else
/* Exactly len bytes, or the connection is no good any more */
static inline int __smolmqtt_read_all(struct smolmqtt *m, void *buf, int len)
{
	return read_full(m->fd, buf, len) == len ? 0 : -SMOLMQTT_ERR_IO;
}
#endif

/* Give the socket up after a failure */
static inline int __smolmqtt_drop(struct smolmqtt *m, int err)
{
	close(m->fd);
	m->fd = -1;

	return err;
}

/* "Remaining length" is a base-128 varint of up to 4 bytes */
static inline int __smolmqtt_encode_len(uint32_t value, uint8_t *out)
{
	int i = 0;

	do {
		uint8_t byte = value & 0x7f;

		value >>= 7;
		if (value)
			byte |= 0x80;
		out[i++] = byte;
	} while (value && i < 4);

	return i;
}

static inline int __smolmqtt_read_len(struct smolmqtt *m, uint32_t *value)
{
	uint32_t v = 0;
	int shift = 0;
	int i;

	for (i = 0; i < 4; i++) {
		uint8_t byte;
		int ret = __smolmqtt_read_all(m, &byte, 1);

		if (ret)
			return ret;

		v |= (uint32_t) (byte & 0x7f) << shift;
		if (!(byte & 0x80)) {
			*value = v;
			return 0;
		}
		shift += 7;
	}

	return -SMOLMQTT_ERR_PROTO;
}

/*
 * Read control packets until one of type `want' arrives, and leave its
 * variable header and payload in buf with the length in *remlen.
 *
 * A PINGRESP on the way to something else is skipped rather than being read
 * as a malformed answer, since the broker answers a ping when it likes and
 * with SMOLMQTT_KEEPALIVE one can be in flight at any moment. Anything else
 * that is not `want' is still a protocol error: this is used only where the
 * next packet is an acknowledgement of what was just sent.
 */
static inline int __smolmqtt_await(struct smolmqtt *m, uint8_t want,
				   uint8_t *buf, uint32_t bufsz,
				   uint32_t *remlen)
{
	for (;;) {
		uint8_t fixed;
		uint32_t len;
		int ret = __smolmqtt_read_all(m, &fixed, 1);

		if (ret)
			return ret;

		ret = __smolmqtt_read_len(m, &len);
		if (ret)
			return ret;

		if (len > bufsz)
			return -SMOLMQTT_ERR_TOOBIG;
		if (len) {
			ret = __smolmqtt_read_all(m, buf, (int) len);
			if (ret)
				return ret;
		}

		if ((fixed & 0xf0) == SMOLMQTT_PKT_PINGRESP &&
		    want != SMOLMQTT_PKT_PINGRESP)
			continue;
		if ((fixed & 0xf0) != want)
			return -SMOLMQTT_ERR_PROTO;

		*remlen = len;

		return 0;
	}
}

static inline uint8_t *__smolmqtt_put_u16(uint8_t *p, uint16_t v)
{
	put_unaligned_be16(p, v);

	return p + 2;
}

/* MQTT string: 16-bit length then the bytes */
static inline uint8_t *__smolmqtt_put_str(uint8_t *p, const char *s,
					  uint16_t len)
{
	p = __smolmqtt_put_u16(p, len);
	memcpy(p, s, len);
	return p + len;
}

/*
 * A Last Will: what the broker publishes for this client when the connection
 * goes without a DISCONNECT -- the process killed, the machine gone, the
 * keepalive missed. A clean smolmqtt_disconnect() does not send it. An empty
 * retained will clears a retained message the client published.
 */
struct smolmqtt_will {
	const char *topic;
	const void *payload;
	uint16_t payload_len;
	uint8_t qos;
	bool retain;
};

/* The CONNECT packet's variable header and payload have to fit this */
#define SMOLMQTT_CONNECT_MAX	512

static inline int smolmqtt_connect_will(struct smolmqtt *m,
					const char *broker_ip, int port,
					const char *client_id,
					const struct smolmqtt_will *will)
{
	uint8_t hdr = SMOLMQTT_PKT_CONNECT;
	struct sockaddr_in addr;
	struct in_addr in;
	uint8_t pkt[SMOLMQTT_CONNECT_MAX];
	uint8_t *p = pkt;
	uint8_t rem[4];
	uint8_t ack[16];
	uint32_t acklen;
	uint8_t flags = 0x02;		/* clean session */
	size_t need;
	int nrem;
	int ret;

	m->next_packet_id = 1;

	/* 10 for the variable header, then a 2 byte length per string */
	need = 10 + 2 + strlen(client_id);
	if (will) {
		if (will->qos > 1)
			return -SMOLMQTT_ERR_PROTO;
		need += 2 + strlen(will->topic) + 2 + will->payload_len;
		flags |= 0x04 | (uint8_t) (will->qos << 3) |
			 (will->retain ? 0x20 : 0);
	}
	if (need > sizeof(pkt))
		return -SMOLMQTT_ERR_TOOBIG;

	if (!inet_aton(broker_ip, &in))
		return -SMOLMQTT_ERR_BADADDR;

	m->fd = socket(AF_INET, SOCK_STREAM, 0);
	if (m->fd < 0)
		return -SMOLMQTT_ERR_SOCKET;

	sockaddr_in_init(&addr, in.s_addr, port);
	if (connect(m->fd, (struct sockaddr *) &addr, sizeof(addr)) < 0)
		return __smolmqtt_drop(m, -SMOLMQTT_ERR_CONNECT);

#ifdef SMOLMQTT_KEEPALIVE
	/* Before the CONNACK read below, which is a blocking read too */
	ret = __smolmqtt_set_timeouts(m);
	if (ret)
		return __smolmqtt_drop(m, ret);
#endif

	p = __smolmqtt_put_str(p, "MQTT", 4);
	*p++ = 0x04;			/* protocol level 4 = 3.1.1 */
	*p++ = flags;
#ifdef SMOLMQTT_KEEPALIVE
	p = __smolmqtt_put_u16(p, SMOLMQTT_KEEPALIVE);
#else
	p = __smolmqtt_put_u16(p, m->keepalive);
#endif
	p = __smolmqtt_put_str(p, client_id, strlen(client_id));
	if (will) {
		p = __smolmqtt_put_str(p, will->topic, strlen(will->topic));
		p = __smolmqtt_put_str(p, will->payload ? will->payload : "",
					 will->payload_len);
	}

	nrem = __smolmqtt_encode_len((uint32_t) (p - pkt), rem);

	if (__smolmqtt_write_all(m, &hdr, 1) ||
	    __smolmqtt_write_all(m, rem, nrem) ||
	    __smolmqtt_write_all(m, pkt, p - pkt))
		return __smolmqtt_drop(m, -SMOLMQTT_ERR_IO);

	ret = __smolmqtt_await(m, SMOLMQTT_PKT_CONNACK, ack, sizeof(ack),
			       &acklen);
	if (ret)
		return __smolmqtt_drop(m, ret);

	/* Session-present flag then the return code */
	if (acklen < 2)
		return __smolmqtt_drop(m, -SMOLMQTT_ERR_PROTO);

	if (ack[1] != 0)
		return __smolmqtt_drop(m, -SMOLMQTT_ERR_REFUSED);

	verbose("smolmqtt: connected to %s:%d as '%s'\n", broker_ip, port,
		client_id);

	return 0;
}

static inline int smolmqtt_connect(struct smolmqtt *m, const char *broker_ip,
				   int port, const char *client_id)
{
	return smolmqtt_connect_will(m, broker_ip, port, client_id, NULL);
}

static inline void smolmqtt_disconnect(struct smolmqtt *m)
{
	uint8_t pkt[2] = { SMOLMQTT_PKT_DISCONNECT, 0x00 };

	if (m->fd >= 0) {
		__smolmqtt_write_all(m, pkt, sizeof(pkt));
		close(m->fd);
		m->fd = -1;
	}
}

/* qos 0 or 1; qos 1 blocks for the PUBACK */
static inline int smolmqtt_publish(struct smolmqtt *m, const char *topic,
				   const void *payload, uint32_t payload_len,
				   uint8_t qos, bool retain)
{
	uint8_t hdr[5];
	uint8_t vh[256];
	uint8_t *p = vh;
	uint16_t packet_id = 0;
	uint32_t varlen;
	int nrem, ret;

	p = __smolmqtt_put_str(p, topic, strlen(topic));
	if (qos) {
		packet_id = m->next_packet_id++;
		if (!m->next_packet_id)
			m->next_packet_id = 1;
		p = __smolmqtt_put_u16(p, packet_id);
	}

	varlen = (uint32_t) (p - vh) + payload_len;

	hdr[0] = SMOLMQTT_PKT_PUBLISH | (uint8_t) (qos << SMOLMQTT_PUB_QOS_SHIFT)
	       | (retain ? SMOLMQTT_PUB_RETAIN : 0);
	nrem = __smolmqtt_encode_len(varlen, hdr + 1);

	if (__smolmqtt_write_all(m, hdr, 1 + nrem) ||
	    __smolmqtt_write_all(m, vh, p - vh) ||
	    __smolmqtt_write_all(m, payload, payload_len))
		return -SMOLMQTT_ERR_IO;

	if (qos == 1) {
		uint8_t ack[16];
		uint32_t acklen;

		ret = __smolmqtt_await(m, SMOLMQTT_PKT_PUBACK, ack,
				       sizeof(ack), &acklen);
		if (ret)
			return ret;
		if (acklen < 2 || get_unaligned_be16(ack) != packet_id)
			return -SMOLMQTT_ERR_PROTO;
	}

	verbose("smolmqtt: published %u bytes to '%s' (qos %u)\n", payload_len,
		topic, qos);

	return 0;
}

/* Subscribe to one topic filter; blocks for the SUBACK */
static inline int smolmqtt_subscribe(struct smolmqtt *m, const char *topic,
				     uint8_t qos)
{
	uint8_t hdr[5];
	uint8_t vh[256];
	uint8_t *p = vh;
	uint16_t packet_id;
	uint8_t ack[16];
	uint32_t acklen;
	int nrem, ret;

	packet_id = m->next_packet_id++;
	if (!m->next_packet_id)
		m->next_packet_id = 1;

	p = __smolmqtt_put_u16(p, packet_id);
	p = __smolmqtt_put_str(p, topic, strlen(topic));
	*p++ = qos;

	/* SUBSCRIBE is one of the types with mandatory flags 0b0010 */
	hdr[0] = SMOLMQTT_PKT_SUBSCRIBE | 0x02;
	nrem = __smolmqtt_encode_len((uint32_t) (p - vh), hdr + 1);

	if (__smolmqtt_write_all(m, hdr, 1 + nrem) ||
	    __smolmqtt_write_all(m, vh, p - vh))
		return -SMOLMQTT_ERR_IO;

	ret = __smolmqtt_await(m, SMOLMQTT_PKT_SUBACK, ack, sizeof(ack),
			       &acklen);
	if (ret)
		return ret;

	/* The packet id then one return code per topic filter, so three */
	if (acklen < 3 || get_unaligned_be16(ack) != packet_id)
		return -SMOLMQTT_ERR_PROTO;
	if (ack[2] & 0x80)
		return -SMOLMQTT_ERR_REFUSED;

	verbose("smolmqtt: subscribed to '%s' (granted qos %u)\n", topic,
		ack[2]);

	return 0;
}

/*
 * Read one control packet; if it is a PUBLISH, hand it to cb. Blocks until a
 * packet arrives. Other packet types are consumed and ignored.
 */
static inline int smolmqtt_poll(struct smolmqtt *m, smolmqtt_message_cb cb,
				void *priv)
{
	uint8_t fixed;
	uint32_t remlen;
	uint8_t buf[SMOLMQTT_RXBUF_SZ];
	int ret;

	ret = __smolmqtt_read_all(m, &fixed, 1);
	if (ret)
		return ret;

	ret = __smolmqtt_read_len(m, &remlen);
	if (ret)
		return ret;

	if (remlen > sizeof(buf))
		return -SMOLMQTT_ERR_TOOBIG;

	if (remlen) {
		ret = __smolmqtt_read_all(m, buf, remlen);
		if (ret)
			return ret;
	}

	if ((fixed & 0xf0) == SMOLMQTT_PKT_PUBLISH) {
		struct smolmqtt_message msg = { 0 };
		uint8_t qos = (fixed >> SMOLMQTT_PUB_QOS_SHIFT) & 0x03;
		uint32_t off;
		uint16_t tlen;

		if (remlen < 2)
			return -SMOLMQTT_ERR_PROTO;

		tlen = get_unaligned_be16(buf);
		off = 2 + tlen;
		if (off > remlen)
			return -SMOLMQTT_ERR_PROTO;

		msg.topic = (const char *) (buf + 2);
		msg.topic_len = tlen;
		msg.qos = qos;
		msg.retain = fixed & SMOLMQTT_PUB_RETAIN;

		if (qos > 0) {
			uint16_t pid;

			if (off + 2 > remlen)
				return -SMOLMQTT_ERR_PROTO;
			pid = get_unaligned_be16(buf + off);
			off += 2;

			if (qos == 1) {
				uint8_t ack[4] = { SMOLMQTT_PKT_PUBACK, 0x02 };

				put_unaligned_be16(ack + 2, pid);
				if (__smolmqtt_write_all(m, ack, sizeof(ack)))
					return -SMOLMQTT_ERR_IO;
			}
		}

		msg.payload = buf + off;
		msg.payload_len = remlen - off;

		if (cb)
			cb(m, &msg, priv);
	}

	return 0;
}

static inline int smolmqtt_ping(struct smolmqtt *m)
{
	uint8_t req[2] = { SMOLMQTT_PKT_PINGREQ, 0x00 };
	uint8_t ack[16];
	uint32_t acklen;
	int ret;

	if (__smolmqtt_write_all(m, req, sizeof(req)))
		return -SMOLMQTT_ERR_IO;

	ret = __smolmqtt_await(m, SMOLMQTT_PKT_PINGRESP, ack, sizeof(ack),
			       &acklen);
	if (ret)
		return ret;

	return 0;
}

#endif /* _SMOLMQTT_H */
