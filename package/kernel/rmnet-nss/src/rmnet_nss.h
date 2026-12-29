/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2019-2021, The Linux Foundation. All rights reserved. */
#ifndef _RMNET_NSS_H_
#define _RMNET_NSS_H_

#include <linux/netdevice.h>
#include <linux/skbuff.h>

struct rmnet_nss_cb {
	int (*nss_create)(struct net_device *dev);
	int (*nss_free)(struct net_device *dev);
	int (*nss_tx)(struct sk_buff *skb);
};

#endif
