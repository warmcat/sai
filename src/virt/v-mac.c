/*
 * sai-virt - v-mac.c
 *
 * Copyright (C) 2019 - 2026 Andy Green <andy@warmcat.com>
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation:
 *  version 2.1 of the License.
 *
 * The MACs of a VM's NICs, whatever runs it
 */

#include <libwebsockets.h>
#include <string.h>

#include "v-private.h"

/*
 * The MACs of a VM's NICs are made from our host name, its VM name and which
 * NIC it is, so a VM slot has the same MACs every time it's spawned.
 *
 * With new random ones each time, to the DHCP server every spawn was a
 * client it had never seen: it had to find it an address, often checking
 * first that nothing answered on it, and every spawn left another lease
 * held until it expired, shrinking the pool.  A burst of spawns at once
 * waited many seconds for their addresses.  A client it knows, it gives its
 * address straight back.
 *
 * They're locally administered unicast, from a hash, so they don't clash
 * with real NICs, or other virt hosts' VMs on the same network.
 *
 * Returns nonzero if one couldn't be made.
 */

int
saiv_vm_mac(const struct sai_virt *virt, const saiv_vm_t *vm, int nic,
	    uint8_t mac[6])
{
	struct lws_genhash_ctx ctx;
	uint8_t h[LWS_GENHASH_LARGEST];
	char seed[160];
	int n;

	n = lws_snprintf(seed, sizeof(seed), "%s/%s/%d", virt->hostname,
			 vm->name, nic);
	if (lws_genhash_init(&ctx, LWS_GENHASH_TYPE_SHA256))
		return 1;
	if (lws_genhash_update(&ctx, seed, (size_t)n)) {
		lws_genhash_destroy(&ctx, NULL);
		return 1;
	}
	if (lws_genhash_destroy(&ctx, h))
		return 1;

	/* locally administered, unicast */
	h[0] = (uint8_t)((h[0] & 0xfc) | 0x02);
	memcpy(mac, h, 6);

	return 0;
}
