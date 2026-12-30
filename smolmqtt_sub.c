/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Subscribe to a topic and print each message as it arrives.
 *
 *	./smolmqtt_sub <broker_ip> <topic>
 *
 * A line a message, "<topic>: <payload>", the payload written whole as it
 * came -- any length up to what smolmqtt receives, NULs and all -- and
 * flushed, so a capture redirected to a file is complete up to the moment
 * it is stopped.
 */
#define SMOLMQTT_RXBUF_SZ	4096
#include "smolmqtt.h"

#ifndef NOLIBC
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#endif

#include "config.h"
#include "inc/printing.h"

#define USAGE	"usage: %s <broker_ip> <topic>\n"

static void on_msg(struct smolmqtt *m, const struct smolmqtt_message *msg,
		   void *priv)
{
	(void) m;
	(void) priv;

	fwrite(msg->topic, 1, msg->topic_len, stdout);
	fputs(": ", stdout);
	fwrite(msg->payload, 1, msg->payload_len, stdout);
	putchar('\n');
	fflush(stdout);
}

int main(int argc, char **argv, char **envp)
{
	struct smolmqtt m = { 0 };
	char clientid[64];
	int ret;

	(void)envp;

	if (argc != 3) {
		usage(USAGE, argv[0]);
		return 1;
	}

	snprintf(clientid, sizeof(clientid), "smolmqtt-sub-%d", (int) getpid());

	ret = smolmqtt_connect(&m, argv[1], 1883, clientid);
	if (ret) {
		error("connect failed: %d\n", ret);
		return 1;
	}

	ret = smolmqtt_subscribe(&m, argv[2], 0);
	if (ret) {
		error("subscribe failed: %d\n", ret);
		smolmqtt_disconnect(&m);
		return 1;
	}
	printf("subscribed to %s, waiting for messages...\n", argv[2]);
	fflush(stdout);

	for (;;) {
		ret = smolmqtt_poll(&m, on_msg, NULL);
		if (ret) {
			error("poll failed: %d\n", ret);
			break;
		}
	}

	smolmqtt_disconnect(&m);
	return 1;
}
