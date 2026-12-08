/*
 * netlink interface
 *
 * Copyright (c) 2017 Goodix
 */
#include <linux/init.h>
#include <linux/module.h>
#include <linux/timer.h>
#include <linux/time.h>
#include <linux/types.h>
#include <net/sock.h>
#include <net/netlink.h>

#define NETLINK_TEST 25
#define MAX_MSGSIZE 32
static u32 portid;
static struct sock *nl_sk;

void sendnlmsg(char *message)
{
	struct sk_buff *skb;
	struct nlmsghdr *nlh;
	u32 destination = READ_ONCE(portid);
	int ret;

	if (!message || !nl_sk || !destination)
		return;
	skb = nlmsg_new(MAX_MSGSIZE, GFP_KERNEL);
	if (!skb)
		return;
	nlh = nlmsg_put(skb, 0, 0, 0, MAX_MSGSIZE, 0);
	if (!nlh) {
		kfree_skb(skb);
		return;
	}
	memset(nlmsg_data(nlh), 0, MAX_MSGSIZE);
	/* The Goodix HAL reads the event code in the first payload byte. */
	*(u8 *)nlmsg_data(nlh) = message[0];
	ret = netlink_unicast(nl_sk, skb, destination, MSG_DONTWAIT);
	if (ret < 0)
		pr_debug("netlink event delivery failed: %d\n", ret);
}

static void nl_data_ready(struct sk_buff *skb)
{
	if (nlmsg_ok(nlmsg_hdr(skb), skb->len))
		WRITE_ONCE(portid, NETLINK_CB(skb).portid);
}

int netlink_init(void)
{
	struct netlink_kernel_cfg cfg = {
		.input = nl_data_ready,
	};

	nl_sk = netlink_kernel_create(&init_net, NETLINK_TEST, &cfg);
	return nl_sk ? 0 : -ENOMEM;
}

void netlink_exit(void)
{
	if (nl_sk != NULL) {
		netlink_kernel_release(nl_sk);
		nl_sk = NULL;
	}

	pr_info("self module exited\n");
}
