// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2019-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022 Qualcomm Innovation Center, Inc. All rights reserved.
 *
 * Bridges Linux mainline rmnet (ARPHRD_RAWIP, e.g. rmnet_data0 over mhi_hwip0)
 * and vendor QMAP interfaces to Qualcomm NSS Core 1 (nss_rmnet_rx) + C2C.
 */
#include <linux/atomic.h>
#include <linux/etherdevice.h>
#include <linux/hashtable.h>
#include <linux/if_arp.h>
#include <linux/if_ether.h>
#include <linux/init.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/netdevice.h>
#include <linux/rcupdate.h>
#include <linux/rtnetlink.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <linux/version.h>
#include <net/gro.h>
#include <net/rtnetlink.h>
#include <nss_api_if.h>

#include "rmnet_nss.h"

#define RMNET_NSS_HASH_BITS 8
#define RMNET_NSS_EX_MAGIC 0x524e5353U /* "RNSS" */
#define RMNET_NSS_EX_CB_OFF (sizeof(((struct sk_buff *)0)->cb) - sizeof(u32))
#define RMNET_NSS_TX_MAX_RETRIES 4

static DEFINE_HASHTABLE(rmnet_nss_ctx_hashtable, RMNET_NSS_HASH_BITS);
static DEFINE_SPINLOCK(rmnet_nss_lock);

static bool auto_attach = true;
module_param(auto_attach, bool, 0644);
MODULE_PARM_DESC(auto_attach,
		 "Automatically attach mainline Linux rmnet VND devices to NSS Core 1");

struct rmnet_nss_cb *rmnet_nss_callbacks;
EXPORT_SYMBOL(rmnet_nss_callbacks);

struct rmnet_nss_ctx {
	struct hlist_node hnode;
	struct net_device *rmnet_dev;
	struct nss_rmnet_rx_handle *nss_ctx;
	bool rx_handler_attached;
};

enum __rmnet_nss_stat {
	RMNET_NSS_RX_ETH,
	RMNET_NSS_RX_FAIL,
	RMNET_NSS_RX_NON_ETH,
	RMNET_NSS_RX_BUSY,
	RMNET_NSS_TX_NO_CTX,
	RMNET_NSS_TX_SUCCESS,
	RMNET_NSS_TX_FAIL,
	RMNET_NSS_TX_NONLINEAR,
	RMNET_NSS_TX_BAD_IP,
	RMNET_NSS_EXCEPTIONS,
	RMNET_NSS_EX_BAD_HDR,
	RMNET_NSS_EX_BAD_IP,
	RMNET_NSS_EX_SUCCESS,
	RMNET_NSS_TX_BAD_FRAGS,
	RMNET_NSS_TX_LINEARIZE_FAILS,
	RMNET_NSS_TX_NON_ZERO_HEADLEN_FRAGS,
	RMNET_NSS_TX_BUSY_LOOP,
	RMNET_NSS_TX_BUSY_FALLBACK,
	RMNET_NSS_RX_BYPASS_GSO,
	RMNET_NSS_NUM_STATS,
};

static atomic_long_t rmnet_nss_stats[RMNET_NSS_NUM_STATS];

static int rmnet_nss_stat_get(char *buf, const struct kernel_param *kp)
{
	const atomic_long_t *val = kp->arg;

	return sysfs_emit(buf, "%ld\n", atomic_long_read(val));
}

static const struct kernel_param_ops rmnet_nss_stat_ops = {
	.get = rmnet_nss_stat_get,
};

#define RMNET_NSS_STAT(name, counter, desc) \
	module_param_cb(name, &rmnet_nss_stat_ops, &rmnet_nss_stats[counter], 0444); \
	MODULE_PARM_DESC(name, desc)

RMNET_NSS_STAT(rmnet_nss_rx_ethernet, RMNET_NSS_RX_ETH,
	       "Number of Ethernet headers successfully removed");
RMNET_NSS_STAT(rmnet_nss_rx_fail, RMNET_NSS_RX_FAIL,
	       "Number of Ethernet headers that could not be removed");
RMNET_NSS_STAT(rmnet_nss_rx_non_ethernet, RMNET_NSS_RX_NON_ETH,
	       "Number of non-Ethernet packets received");
RMNET_NSS_STAT(rmnet_nss_rx_busy, RMNET_NSS_RX_BUSY,
	       "Number of UL packets dropped because rmnet_data device was busy");
RMNET_NSS_STAT(rmnet_nss_tx_slow, RMNET_NSS_TX_NO_CTX,
	       "Number of DL packets sent over non-NSS-accelerated rmnet device");
RMNET_NSS_STAT(rmnet_nss_tx_fast, RMNET_NSS_TX_SUCCESS,
	       "Number of DL packets sent to NSS Core 1 rmnet_rx");
RMNET_NSS_STAT(rmnet_nss_tx_fail, RMNET_NSS_TX_FAIL,
	       "Number of DL packets that NSS could not accept");
RMNET_NSS_STAT(rmnet_nss_tx_nonlinear, RMNET_NSS_TX_NONLINEAR,
	       "Number of non-linear DL packets sent to NSS");
RMNET_NSS_STAT(rmnet_nss_tx_invalid_ip, RMNET_NSS_TX_BAD_IP,
	       "Number of ingress packets with invalid IP headers");
RMNET_NSS_STAT(rmnet_nss_tx_invalid_frags, RMNET_NSS_TX_BAD_FRAGS,
	       "Number of ingress packets with invalid frag format");
RMNET_NSS_STAT(rmnet_nss_tx_linearize_fail, RMNET_NSS_TX_LINEARIZE_FAILS,
	       "Number of ingress packets where linearize in tx fails");
RMNET_NSS_STAT(rmnet_nss_tx_exceptions, RMNET_NSS_EXCEPTIONS,
	       "Number of times DL exception handler was invoked by NSS");
RMNET_NSS_STAT(rmnet_nss_exception_non_ethernet, RMNET_NSS_EX_BAD_HDR,
	       "Number of non-Ethernet exception packets");
RMNET_NSS_STAT(rmnet_nss_exception_invalid_ip, RMNET_NSS_EX_BAD_IP,
	       "Number of exception packets with invalid IP headers");
RMNET_NSS_STAT(rmnet_nss_exception_success, RMNET_NSS_EX_SUCCESS,
	       "Number of exception packets delivered cleanly to Linux stack");
RMNET_NSS_STAT(rmnet_nss_tx_non_zero_headlen_frags, RMNET_NSS_TX_NON_ZERO_HEADLEN_FRAGS,
	       "Number of packets with non-zero headlen");
RMNET_NSS_STAT(rmnet_nss_tx_busy_loop, RMNET_NSS_TX_BUSY_LOOP,
	       "Number of NSS queue busy retries");
RMNET_NSS_STAT(rmnet_nss_tx_busy_fallback, RMNET_NSS_TX_BUSY_FALLBACK,
	       "Number of DL packets cleanly fallen back to Linux after NSS queue full");
RMNET_NSS_STAT(rmnet_nss_rx_bypass_gso, RMNET_NSS_RX_BYPASS_GSO,
	       "Number of GSO/multi-frag DL packets bypassed to Linux stack");

static inline void rmnet_nss_inc_stat(enum __rmnet_nss_stat stat)
{
	if (stat >= 0 && stat < RMNET_NSS_NUM_STATS)
		atomic_long_inc(&rmnet_nss_stats[stat]);
}

static inline void rmnet_nss_mark_exception_skb(struct sk_buff *skb)
{
	u32 magic = RMNET_NSS_EX_MAGIC;

	memcpy(&skb->cb[RMNET_NSS_EX_CB_OFF], &magic, sizeof(magic));
	skb->cb[0] = 1;
}

static inline bool rmnet_nss_is_exception_skb(const struct sk_buff *skb)
{
	u32 magic;

	memcpy(&magic, &skb->cb[RMNET_NSS_EX_CB_OFF], sizeof(magic));
	return magic == RMNET_NSS_EX_MAGIC;
}

static inline void rmnet_nss_clear_exception_skb(struct sk_buff *skb)
{
	u32 zero = 0;

	memcpy(&skb->cb[RMNET_NSS_EX_CB_OFF], &zero, sizeof(zero));
	skb->cb[0] = 0;
}

static struct rmnet_nss_ctx *rmnet_nss_find_ctx_rcu(struct net_device *dev)
{
	struct rmnet_nss_ctx *ctx;
	u32 hash = hash_ptr(dev, HASH_BITS(rmnet_nss_ctx_hashtable));

	hlist_for_each_entry_rcu(ctx, &rmnet_nss_ctx_hashtable[hash], hnode) {
		if (ctx->rmnet_dev == dev)
			return ctx;
	}

	return NULL;
}

static struct rmnet_nss_ctx *rmnet_nss_find_ctx_locked(struct net_device *dev)
{
	struct rmnet_nss_ctx *ctx;
	u32 hash = hash_ptr(dev, HASH_BITS(rmnet_nss_ctx_hashtable));

	hlist_for_each_entry(ctx, &rmnet_nss_ctx_hashtable[hash], hnode) {
		if (ctx->rmnet_dev == dev)
			return ctx;
	}

	return NULL;
}

static void rmnet_nss_destroy_ctx(struct rmnet_nss_ctx *ctx)
{
	if (!ctx)
		return;

	nss_rmnet_rx_xmit_callback_unregister(ctx->nss_ctx);
	nss_rmnet_rx_destroy_sync(ctx->nss_ctx);
	kfree(ctx);
}

/* Pull off dummy Ethernet header added for NSS */
static int rmnet_nss_ethhdr_pull(struct sk_buff *skb)
{
	if (!skb->protocol || skb->protocol == htons(ETH_P_802_3) ||
	    skb->protocol == htons(ETH_P_IP) ||
	    skb->protocol == htons(ETH_P_IPV6)) {
		void *ret = skb_pull(skb, sizeof(struct ethhdr));

		rmnet_nss_inc_stat(ret ? RMNET_NSS_RX_ETH : RMNET_NSS_RX_FAIL);
		return !ret;
	}

	rmnet_nss_inc_stat(RMNET_NSS_RX_NON_ETH);
	return -1;
}

static int rmnet_nss_handle_non_zero_headlen(struct sk_buff *skb)
{
	struct iphdr *iph;
	unsigned int l3_len, min_len;
	u8 transport;

	if (skb_headlen(skb) < sizeof(struct iphdr)) {
		rmnet_nss_inc_stat(RMNET_NSS_TX_BAD_IP);
		return -EINVAL;
	}

	iph = (struct iphdr *)skb->data;

	if (iph->version == 4) {
		if (iph->ihl < 5) {
			rmnet_nss_inc_stat(RMNET_NSS_TX_BAD_IP);
			return -EINVAL;
		}
		l3_len = iph->ihl * 4;
		transport = iph->protocol;
	} else if (iph->version == 6) {
		struct ipv6hdr *ip6h = (struct ipv6hdr *)iph;

		if (skb_headlen(skb) < sizeof(struct ipv6hdr)) {
			if (skb_linearize(skb)) {
				rmnet_nss_inc_stat(RMNET_NSS_TX_LINEARIZE_FAILS);
				return -EINVAL;
			}
			return 0;
		}
		l3_len = sizeof(struct ipv6hdr);
		transport = ip6h->nexthdr;
	} else {
		rmnet_nss_inc_stat(RMNET_NSS_TX_BAD_IP);
		return -EINVAL;
	}

	if (transport == IPPROTO_TCP) {
		min_len = l3_len + sizeof(struct tcphdr);
	} else if (transport == IPPROTO_UDP) {
		min_len = l3_len + sizeof(struct udphdr);
	} else {
		if (skb_linearize(skb)) {
			rmnet_nss_inc_stat(RMNET_NSS_TX_LINEARIZE_FAILS);
			return -EINVAL;
		}
		return 0;
	}

	if (skb_headlen(skb) < min_len) {
		if (skb_linearize(skb)) {
			rmnet_nss_inc_stat(RMNET_NSS_TX_LINEARIZE_FAILS);
			return -EINVAL;
		}
	}

	return 0;
}

/* Copy headers to linear section for non-linear single-frag packets */
static int rmnet_nss_adjust_header(struct sk_buff *skb)
{
	struct iphdr *iph;
	skb_frag_t *frag;
	unsigned int bytes = 0;
	u8 transport;

	if (skb_shinfo(skb)->nr_frags != 1) {
		rmnet_nss_inc_stat(RMNET_NSS_TX_BAD_FRAGS);
		return -EINVAL;
	}

	if (skb_headlen(skb)) {
		rmnet_nss_inc_stat(RMNET_NSS_TX_NON_ZERO_HEADLEN_FRAGS);
		return rmnet_nss_handle_non_zero_headlen(skb);
	}

	frag = &skb_shinfo(skb)->frags[0];
	if (skb_frag_size(frag) < sizeof(struct iphdr)) {
		rmnet_nss_inc_stat(RMNET_NSS_TX_BAD_IP);
		return -EINVAL;
	}
	iph = (struct iphdr *)(skb_frag_address(frag));

	if (iph->version == 4) {
		if (iph->ihl < 5) {
			rmnet_nss_inc_stat(RMNET_NSS_TX_BAD_IP);
			return -EINVAL;
		}
		bytes = iph->ihl * 4;
		transport = iph->protocol;
	} else if (iph->version == 6) {
		struct ipv6hdr *ip6h = (struct ipv6hdr *)iph;

		if (skb_frag_size(frag) < sizeof(struct ipv6hdr)) {
			rmnet_nss_inc_stat(RMNET_NSS_TX_BAD_IP);
			return -EINVAL;
		}
		bytes = sizeof(struct ipv6hdr);
		transport = ip6h->nexthdr;
	} else {
		rmnet_nss_inc_stat(RMNET_NSS_TX_BAD_IP);
		return -EINVAL;
	}

	if (transport == IPPROTO_TCP) {
		struct tcphdr *th;

		if (bytes + sizeof(struct tcphdr) > skb_frag_size(frag)) {
			rmnet_nss_inc_stat(RMNET_NSS_TX_BAD_FRAGS);
			return -EINVAL;
		}
		th = (struct tcphdr *)((u8 *)iph + bytes);
		if (th->doff < 5) {
			rmnet_nss_inc_stat(RMNET_NSS_TX_BAD_FRAGS);
			return -EINVAL;
		}
		bytes += th->doff * 4;
	} else if (transport == IPPROTO_UDP) {
		bytes += sizeof(struct udphdr);
	} else {
		if (skb_linearize(skb)) {
			rmnet_nss_inc_stat(RMNET_NSS_TX_LINEARIZE_FAILS);
			return -EINVAL;
		}
		return 0;
	}

	if (bytes > skb_frag_size(frag)) {
		rmnet_nss_inc_stat(RMNET_NSS_TX_BAD_FRAGS);
		return -EINVAL;
	}

	if (skb_cow_head(skb, bytes + sizeof(struct ethhdr))) {
		rmnet_nss_inc_stat(RMNET_NSS_TX_LINEARIZE_FAILS);
		return -ENOMEM;
	}

	skb_push(skb, bytes);
	memcpy(skb->data, iph, bytes);

	skb->len -= bytes;
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0))
	frag->offset += bytes;
#elif (LINUX_VERSION_CODE >= KERNEL_VERSION(5, 4, 0))
	frag->bv_offset += bytes;
#else
	frag->page_offset += bytes;
#endif
	skb_frag_size_sub(frag, bytes);
	skb->data_len -= bytes;

	return 0;
}

/*
 * Called by NSS Core 1 in the DL exception path (unaccelerated / control /
 * router-local traffic). Strip dummy Ethernet header, tag skb so our
 * rx_handler passes it through, and hand to the Linux stack + ECM.
 */
static void rmnet_nss_receive(struct net_device *dev, struct sk_buff *skb,
			      struct napi_struct *napi)
{
	rmnet_nss_inc_stat(RMNET_NSS_EXCEPTIONS);

	if (unlikely(!skb))
		return;

	if (unlikely(skb->len <= sizeof(struct ethhdr) ||
		     rmnet_nss_ethhdr_pull(skb))) {
		rmnet_nss_inc_stat(RMNET_NSS_EX_BAD_HDR);
		goto drop;
	}

	skb_reset_transport_header(skb);
	skb_reset_network_header(skb);
	skb_reset_mac_header(skb);

	skb->pkt_type = PACKET_HOST;
	skb->dev = dev;

	switch (skb->data[0] & 0xF0) {
	case 0x40:
		skb->protocol = htons(ETH_P_IP);
		break;
	case 0x60:
		skb->protocol = htons(ETH_P_IPV6);
		break;
	default:
		rmnet_nss_inc_stat(RMNET_NSS_EX_BAD_IP);
		goto drop;
	}

	rmnet_nss_inc_stat(RMNET_NSS_EX_SUCCESS);
	rmnet_nss_mark_exception_skb(skb);
	netif_receive_skb(skb);
	return;

drop:
	kfree_skb(skb);
}

/*
 * Send a downlink raw-IP skb to NSS Core 1 rmnet_rx.
 * Returns 0 if NSS consumed the skb, or a negative error with skb restored
 * cleanly to its raw-IP state so the caller can pass it to Linux without loss.
 */
static int rmnet_nss_send_to_nss(struct rmnet_nss_ctx *ctx, struct sk_buff *skb)
{
	struct ethhdr *eth;
	nss_tx_status_t rc;
	__be16 orig_proto = skb->protocol;
	unsigned int retries = 0;
	u8 version;

	if (unlikely(skb->len < sizeof(struct iphdr))) {
		rmnet_nss_inc_stat(RMNET_NSS_TX_BAD_IP);
		return -EINVAL;
	}

	if (skb_is_nonlinear(skb)) {
		if (rmnet_nss_adjust_header(skb))
			return -EINVAL;
		rmnet_nss_inc_stat(RMNET_NSS_TX_NONLINEAR);
	}

	version = ((struct iphdr *)skb->data)->version;
	if (unlikely(version != 4 && version != 6)) {
		rmnet_nss_inc_stat(RMNET_NSS_TX_BAD_IP);
		return -EINVAL;
	}

	if (unlikely(skb_cow_head(skb, sizeof(*eth)))) {
		rmnet_nss_inc_stat(RMNET_NSS_TX_FAIL);
		return -ENOMEM;
	}

	eth = (struct ethhdr *)skb_push(skb, sizeof(*eth));
	memset(eth->h_dest, 0, ETH_ALEN);
	memset(eth->h_source, 0, ETH_ALEN);
	eth->h_proto = (version == 4) ? htons(ETH_P_IP) : htons(ETH_P_IPV6);
	skb->protocol = htons(ETH_P_802_3);

	do {
		rc = nss_rmnet_rx_tx_buf(ctx->nss_ctx, skb);
		if (likely(rc == NSS_TX_SUCCESS)) {
			rmnet_nss_inc_stat(RMNET_NSS_TX_SUCCESS);
			return 0;
		}
		if (rc != NSS_TX_FAILURE_QUEUE)
			break;
		rmnet_nss_inc_stat(RMNET_NSS_TX_BUSY_LOOP);
		cpu_relax();
	} while (++retries < RMNET_NSS_TX_MAX_RETRIES);

	/* Restore skb to raw-IP state so Linux stack handles it without drops */
	skb_pull(skb, sizeof(*eth));
	skb_reset_network_header(skb);
	skb_reset_mac_header(skb);
	skb->protocol = orig_proto;

	if (rc == NSS_TX_FAILURE_QUEUE) {
		rmnet_nss_inc_stat(RMNET_NSS_TX_BUSY_FALLBACK);
		return -EAGAIN;
	}
	if (rc == NSS_TX_FAILURE_NOT_ENABLED)
		return -EAGAIN;

	rmnet_nss_inc_stat(RMNET_NSS_TX_FAIL);
	return -EIO;
}

/* Legacy vendor callback entry point (e.g. qmi_wwan_q / pcie_mhi) */
static int rmnet_nss_tx(struct sk_buff *skb)
{
	struct rmnet_nss_ctx *ctx;
	struct net_device *dev = skb->dev;
	unsigned int len = skb->len;
	int ret;

	rcu_read_lock();
	ctx = rmnet_nss_find_ctx_rcu(dev);
	if (!ctx) {
		rcu_read_unlock();
		rmnet_nss_inc_stat(RMNET_NSS_TX_NO_CTX);
		return -EINVAL;
	}

	ret = rmnet_nss_send_to_nss(ctx, skb);
	rcu_read_unlock();

	if (ret == 0) {
		dev->stats.rx_packets++;
		dev->stats.rx_bytes += len;
		return 0;
	}

	if (ret == -EAGAIN) {
		rmnet_nss_mark_exception_skb(skb);
		netif_receive_skb(skb);
		return 0;
	}

	kfree_skb(skb);
	return 1;
}

/* rx_handler attached directly to Linux mainline rmnet VND (e.g. rmnet_data0) */
static rx_handler_result_t rmnet_nss_rx_handler(struct sk_buff **pskb)
{
	struct sk_buff *skb = *pskb;
	struct rmnet_nss_ctx *ctx;

	if (unlikely(!skb))
		return RX_HANDLER_CONSUMED;

	if (unlikely(skb->pkt_type == PACKET_LOOPBACK))
		return RX_HANDLER_PASS;

	if (rmnet_nss_is_exception_skb(skb)) {
		rmnet_nss_clear_exception_skb(skb);
		return RX_HANDLER_PASS;
	}

	if (unlikely(skb_is_gso(skb) || skb_has_frag_list(skb) ||
		     skb_shinfo(skb)->nr_frags > 1)) {
		rmnet_nss_inc_stat(RMNET_NSS_RX_BYPASS_GSO);
		return RX_HANDLER_PASS;
	}

	ctx = rcu_dereference(skb->dev->rx_handler_data);
	if (unlikely(!ctx)) {
		rmnet_nss_inc_stat(RMNET_NSS_TX_NO_CTX);
		return RX_HANDLER_PASS;
	}

	if (rmnet_nss_send_to_nss(ctx, skb) == 0)
		return RX_HANDLER_CONSUMED;

	return RX_HANDLER_PASS;
}

/*
 * Called by NSS Core 1 in the UL acceleration path (LAN/Wi-Fi -> Core 0 NAT ->
 * C2C -> Core 1 rmnet_rx -> here -> rmnet_data0 -> QMAPv5 -> mhi_hwip0).
 */
static void rmnet_nss_xmit(struct net_device *dev, struct sk_buff *skb)
{
	int rc;

	if (unlikely(!skb || skb->len <= sizeof(struct ethhdr))) {
		kfree_skb(skb);
		return;
	}

	skb_pull(skb, sizeof(struct ethhdr));
	rmnet_nss_inc_stat(RMNET_NSS_RX_ETH);

	skb_reset_mac_header(skb);
	skb_reset_network_header(skb);
	skb->dev = dev;

	switch (skb->data[0] & 0xF0) {
	case 0x40:
		skb->protocol = htons(ETH_P_IP);
		break;
	case 0x60:
		skb->protocol = htons(ETH_P_IPV6);
		break;
	default:
		rmnet_nss_inc_stat(RMNET_NSS_EX_BAD_IP);
		kfree_skb(skb);
		return;
	}

	rc = dev_queue_xmit(skb);
	if (unlikely(rc != 0))
		rmnet_nss_inc_stat(RMNET_NSS_RX_BUSY);
}

static struct rmnet_nss_ctx *rmnet_nss_create_ctx(struct net_device *dev)
{
	struct rmnet_nss_ctx *ctx;
	u32 hash = hash_ptr(dev, HASH_BITS(rmnet_nss_ctx_hashtable));

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return NULL;

	ctx->rmnet_dev = dev;
	ctx->nss_ctx = nss_rmnet_rx_create(dev);
	if (!ctx->nss_ctx) {
		kfree(ctx);
		return NULL;
	}

	nss_rmnet_rx_register(ctx->nss_ctx, rmnet_nss_receive, dev);
	nss_rmnet_rx_xmit_callback_register(ctx->nss_ctx, rmnet_nss_xmit);

	spin_lock_bh(&rmnet_nss_lock);
	hlist_add_head_rcu(&ctx->hnode, &rmnet_nss_ctx_hashtable[hash]);
	spin_unlock_bh(&rmnet_nss_lock);

	return ctx;
}

static int rmnet_nss_create_vnd(struct net_device *dev)
{
	struct rmnet_nss_ctx *ctx;

	spin_lock_bh(&rmnet_nss_lock);
	ctx = rmnet_nss_find_ctx_locked(dev);
	spin_unlock_bh(&rmnet_nss_lock);
	if (ctx)
		return 0;

	return rmnet_nss_create_ctx(dev) ? 0 : -ENOMEM;
}

static int rmnet_nss_free_vnd(struct net_device *dev)
{
	struct rmnet_nss_ctx *ctx;

	spin_lock_bh(&rmnet_nss_lock);
	ctx = rmnet_nss_find_ctx_locked(dev);
	if (ctx)
		hlist_del_rcu(&ctx->hnode);
	spin_unlock_bh(&rmnet_nss_lock);

	if (ctx) {
		synchronize_rcu();
		rmnet_nss_destroy_ctx(ctx);
	}

	return 0;
}

static bool rmnet_nss_is_mainline_rmnet(const struct net_device *dev)
{
	return dev &&
	       dev->type == ARPHRD_RAWIP &&
	       dev->rtnl_link_ops &&
	       dev->rtnl_link_ops->kind &&
	       !strcmp(dev->rtnl_link_ops->kind, "rmnet");
}

/* Must be called under rtnl_lock() */
static void rmnet_nss_attach_mainline(struct net_device *dev)
{
	struct rmnet_nss_ctx *ctx;
	int rc;

	ASSERT_RTNL();

	spin_lock_bh(&rmnet_nss_lock);
	ctx = rmnet_nss_find_ctx_locked(dev);
	spin_unlock_bh(&rmnet_nss_lock);
	if (ctx)
		return;

	if (rcu_access_pointer(dev->rx_handler)) {
		netdev_warn(dev, "rmnet_nss: rx_handler already occupied; skipping NSS attach\n");
		return;
	}

	/*
	 * QCA NSS ECM indexes RAWIP interfaces by 6-byte dev_addr. Always assign
	 * a fresh unique local-admin address on attach (without altering
	 * ARPHRD_RAWIP) so mhi_swip0 never collides and live rmmod/modprobe
	 * reloads do not reuse a stale ECM ae_interface_identifier cache entry.
	 */
	{
		u8 mac[ETH_ALEN];

		eth_random_addr(mac);
		dev_addr_mod(dev, 0, mac, ETH_ALEN);
	}

	/* Keep DL skbs linear/single-frame for NSS rmnet_rx */
	dev->wanted_features &= ~NETIF_F_GRO;
	dev->features &= ~NETIF_F_GRO;

	ctx = rmnet_nss_create_ctx(dev);
	if (!ctx) {
		netdev_err(dev, "rmnet_nss: nss_rmnet_rx_create failed\n");
		return;
	}

	rc = netdev_rx_handler_register(dev, rmnet_nss_rx_handler, ctx);
	if (rc) {
		netdev_err(dev, "rmnet_nss: rx_handler register failed: %d\n", rc);
		rmnet_nss_free_vnd(dev);
		return;
	}

	ctx->rx_handler_attached = true;
	netdev_info(dev,
		    "rmnet_nss: attached to NSS Core 1 rmnet_rx (ifnum=%d, key=%pM)\n",
		    nss_rmnet_rx_get_ifnum(dev), dev->dev_addr);
}

/* Must be called under rtnl_lock() */
static void rmnet_nss_detach_mainline(struct net_device *dev)
{
	struct rmnet_nss_ctx *ctx;
	bool had_rx_handler = false;

	ASSERT_RTNL();

	spin_lock_bh(&rmnet_nss_lock);
	ctx = rmnet_nss_find_ctx_locked(dev);
	if (ctx) {
		had_rx_handler = ctx->rx_handler_attached;
		hlist_del_rcu(&ctx->hnode);
	}
	spin_unlock_bh(&rmnet_nss_lock);

	if (!ctx)
		return;

	if (had_rx_handler) {
		static const u8 zero_mac[ETH_ALEN] = { 0 };

		netdev_rx_handler_unregister(dev);
		dev_addr_mod(dev, 0, zero_mac, ETH_ALEN);
	}

	synchronize_rcu();
	rmnet_nss_destroy_ctx(ctx);
	netdev_info(dev, "rmnet_nss: detached from NSS Core 1 rmnet_rx\n");
}

static int rmnet_nss_netdev_event(struct notifier_block *nb,
				  unsigned long event, void *ptr)
{
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);

	if (!auto_attach || !rmnet_nss_is_mainline_rmnet(dev))
		return NOTIFY_DONE;

	switch (event) {
	case NETDEV_REGISTER:
		rmnet_nss_attach_mainline(dev);
		break;
	case NETDEV_UNREGISTER:
		rmnet_nss_detach_mainline(dev);
		break;
	default:
		break;
	}

	return NOTIFY_DONE;
}

static struct notifier_block rmnet_nss_notifier = {
	.notifier_call = rmnet_nss_netdev_event,
};

static const struct rmnet_nss_cb rmnet_nss = {
	.nss_create = rmnet_nss_create_vnd,
	.nss_free = rmnet_nss_free_vnd,
	.nss_tx = rmnet_nss_tx,
};

static int __init rmnet_nss_init(void)
{
	int rc;

	BUILD_BUG_ON(sizeof(struct napi_gro_cb) > RMNET_NSS_EX_CB_OFF);

	pr_info("rmnet_nss: initializing (auto_attach=%d)\n", auto_attach);
	RCU_INIT_POINTER(rmnet_nss_callbacks, (struct rmnet_nss_cb *)&rmnet_nss);

	rc = register_netdevice_notifier(&rmnet_nss_notifier);
	if (rc) {
		pr_err("rmnet_nss: register_netdevice_notifier failed: %d\n", rc);
		RCU_INIT_POINTER(rmnet_nss_callbacks, NULL);
		return rc;
	}

	return 0;
}

static void __exit rmnet_nss_exit(void)
{
	struct hlist_node *tmp;
	struct rmnet_nss_ctx *ctx;
	int bkt;

	pr_info("rmnet_nss: exiting\n");
	unregister_netdevice_notifier(&rmnet_nss_notifier);
	RCU_INIT_POINTER(rmnet_nss_callbacks, NULL);

	rtnl_lock();
	hash_for_each_safe(rmnet_nss_ctx_hashtable, bkt, tmp, ctx, hnode) {
		spin_lock_bh(&rmnet_nss_lock);
		hlist_del_rcu(&ctx->hnode);
		spin_unlock_bh(&rmnet_nss_lock);

		if (ctx->rx_handler_attached) {
			static const u8 zero_mac[ETH_ALEN] = { 0 };

			netdev_rx_handler_unregister(ctx->rmnet_dev);
			dev_addr_mod(ctx->rmnet_dev, 0, zero_mac, ETH_ALEN);
		}

		synchronize_rcu();
		rmnet_nss_destroy_ctx(ctx);
	}
	rtnl_unlock();
}

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("RMNET hardware offload bridge for Qualcomm NSS Core 1");
module_init(rmnet_nss_init);
module_exit(rmnet_nss_exit);
