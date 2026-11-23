/*
 * Sai virt definitions src/virt/v-private.h
 *
 * Copyright (C) 2019 - 2026 Andy Green <andy@warmcat.com>
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation:
 *  version 2.1 of the License.
 */

#ifndef SAI_VIRT_V_PRIVATE_H
#define SAI_VIRT_V_PRIVATE_H

#include "../common/include/private.h"
#include <pthread.h>

struct sai_virt;

struct saiv_vm;

struct saiv_plat;

typedef struct sai_virt_ops {
	const char *name;
	int (*init)(struct sai_virt *virt);
	int (*spawn)(struct sai_virt *virt, struct saiv_vm *vm);
	int (*destroy)(struct sai_virt *virt, struct saiv_vm *vm);
	/* 1 = running, 0 = gone / can't make progress, -1 = can't tell */
	int (*alive)(struct sai_virt *virt, struct saiv_vm *vm);
	/* 1 = the VM has address ip, 0 = it doesn't, -1 = can't tell */
	int (*has_addr)(struct sai_virt *virt, struct saiv_vm *vm,
			const char *ip);
	/*
	 * Optional, see v-mem.c.  The RAM in KiB each VM spawned for the
	 * platform is given, or 0 if we can't tell.
	 */
	uint64_t (*plat_ram_kib)(struct sai_virt *virt, struct saiv_plat *vp);
	/*
	 * Optional, see v-mem.c.  What the VM takes of the host's RAM now, in
	 * KiB: of the RAM it was given, what it has touched, and its disk, if
	 * that's held in RAM.  0 for what can't be told.  It's asked for
	 * every VM each time we think about spawning one, so it mustn't wait
	 * on anything, eg, the hypervisor.
	 */
	void (*vm_mem)(struct sai_virt *virt, struct saiv_vm *vm,
		       uint64_t *ram_kib, uint64_t *disk_kib);
} sai_virt_ops_t;

/* a VM that never contacts us at all is given up on after this */
#define SAIV_VM_FIRST_CONTACT_US	(5 * 60 * LWS_US_PER_SEC)
/* builders poll /stay every 20s, tolerate a few late polls under load */
#define SAIV_VM_STAY_TIMEOUT_US		(90 * LWS_US_PER_SEC)
/* how often we check our VMs still exist, and retry failed spawns */
#define SAIV_WATCH_INTERVAL_US		(15 * LWS_US_PER_SEC)
/*
 * A timer of ours firing this much later than it was due means our event loop
 * was stopped, eg, the host was so short of memory it couldn't run us
 */
#define SAIV_STALL_US			(10 * LWS_US_PER_SEC)
/* retry interval for a VM the hypervisor didn't confirm destroyed */
#define SAIV_DESTROY_RETRY_US		(10 * LWS_US_PER_SEC)
/*
 * After a VM leaves without having had any work, with tasks for its platform
 * still unmet, the platform isn't spawned for again for this long, doubling
 * for each round of VMs that does the same, up to the max
 */
#define SAIV_LEFT_EMPTY_HOLD_US		(30 * LWS_US_PER_SEC)
#define SAIV_LEFT_EMPTY_HOLD_MAX_US	(15 * 60 * LWS_US_PER_SEC)
/*
 * Default "spawn_spread": a platform that already has VMs waits this long,
 * for each VM the host is running, since its last spawn before it's given
 * another slot, see saiv_try_spawn()
 */
#define SAIV_SPAWN_SPREAD_S		10

/*
 * Where we keep what we know of our running VMs by default, see state_dir.
 * It only matters while they run: none of them outlives the host's uptime.
 */
#if defined(__APPLE__)
#define SAIV_STATE_DIR			"/Users/Shared/sai-virt"
#else
#define SAIV_STATE_DIR			"/dev/shm"
#endif

/* the most sai platforms one basis VM's builder can offer */
#define SAIV_MAX_PLATFORMS		8

typedef struct saiv_plat {
	lws_dll2_t		list;
	char			name[64];
	/*
	 * The sai platforms the builder in the basis VM offers, so every VM
	 * spawned from it does too.  If the conf gives none, it's just name.
	 */
	char			platforms[SAIV_MAX_PLATFORMS][128];
	int			count_platforms;
	/*
	 * libvirt: the basis domain's disk image.  vz: the basis VM's bundle
	 * directory, see v-vz.c.
	 */
	char			base_image[256];
	char			overlay_size[32];

	/* when we last spawned a VM for it, 0 for never */
	lws_usec_t		last_spawn_us;

	/*
	 * Rounds of VMs in a row that left without ever having work, and until
	 * when we don't spawn another for it because of them, see
	 * saiv_vm_left_empty()
	 */
	int			left_empty;
	lws_usec_t		hold_until_us;

	/*
	 * The RAM each of its VMs is given, 0 until we know; and the most
	 * disk held in RAM we've seen one of its VMs use, and what of that
	 * is kept in state_dir, see v-mem.c
	 */
	uint64_t		ram_kib;
	uint64_t		disk_peak_kib;
	uint64_t		disk_peak_saved_kib;
	/* we said we're not spawning for it until there's the memory */
	char			mem_held;

	lws_dll2_owner_t	vm_owner;
} saiv_plat_t;

typedef struct saiv_vm {
	lws_dll2_t		list;
	saiv_plat_t		*plat;
	char			name[64];
	int			vm_index;
	/* address we last saw its builder use, "" until it asks /whoami */
	char			ip[48];
	/* sai-server has listed its builder as having work */
	char			had_work;
	/*
	 * Which instance of the name it is, its builder's proof of being it,
	 * if the builder has asked for that yet, and the event sai-server
	 * says it's for, "" until it's given a task: see v-token.c
	 */
	char			id[17];
	char			token[SAI_VM_TOKEN_LEN + 1];
	char			token_issued;
	char			event[33];
	lws_sorted_usec_list_t	sul_timeout;
	lws_sorted_usec_list_t	sul_destroy;
} saiv_vm_t;

/*
 * Represents the virt process state
 */
struct sai_virt {
	lws_dll2_owner_t	sai_server_owner; /* servers we connect to */
	lws_dll2_owner_t	plat_owner;	  /* platforms we can spawn */
	struct lws_context	*context;
	struct lws_vhost	*vhost;

	const sai_virt_ops_t	*ops;

	lws_sorted_usec_list_t	sul_watch;
	/* when sul_watch is due, 0 once a stall past it is noticed */
	lws_usec_t		watch_due_us;
	/* when we last noticed our event loop had been stalled, or 0 */
	lws_usec_t		stalled_us;
	/* when a platform held back by spawn_spread may have a slot */
	lws_sorted_usec_list_t	sul_spawn;

	int			running_vms;
	int			max_vms;
	/* "spawn_spread" in the conf, see saiv_try_spawn() */
	int			spawn_spread_s;
	/* "mem_reserve_mb" in the conf, 0 for the default, see v-mem.c */
	int			mem_reserve_mb;

	const char		*bind;		/* iface or address builders reach us on */
	const char		*perms;		/* user:group */
	int			port;		/* port builders reach us on */

	/*
	 * Where we keep what we know of our running VMs, for a sai-virt that
	 * starts while they run, see v-token.c; and for the vz backend, the
	 * VMs' own disks.  "state_dir" in the conf, else SAIV_STATE_DIR.
	 */
	const char		*state_dir;
	/* vz: the helper that runs each VM, "vz_helper" in the conf */
	const char		*vz_helper;

	/* fleet secret shared with sai-server ("link-key" in conf) */
	const char		*link_key;

	char			hostname[64];

	struct lwsac		*pending_tasks_ac;
	struct sai_platform_pending_tasks *pending_tasks;
};

typedef struct saiv_server {
	lws_dll2_t		list;
	struct lws_ss_handle	*ss;
	const char		*url;
	const char		*name;
} saiv_server_t;

LWS_SS_USER_TYPEDEF
	char			payload[200];
	size_t			size;
	size_t			pos;
	struct lws_buflist	*bl_tx;

	/* a message from sai-server, parsed as its pieces arrive */
	struct lejp_ctx		ctx;
	lws_struct_args_t	a;
	char			parsing;
	char			connected;
} saiv_server_link_t;

extern struct sai_virt virt;
extern const lws_ss_info_t ssi_saiv_server_link_t;
#if defined(__APPLE__)
extern const sai_virt_ops_t ops_vz;
#else
extern const sai_virt_ops_t ops_libvirt;
#endif
extern const struct lws_protocols virt_protocols[];

int saiv_config(struct sai_virt *virt, const char *d);
int saiv_config_global(struct sai_virt *virt, const char *filepath);
void saiv_servers_start(struct sai_virt *virt);

void
saiv_vm_timeout_cb(lws_sorted_usec_list_t *sul);

void
saiv_vm_destroy_cb(lws_sorted_usec_list_t *sul);

void
saiv_watch_cb(lws_sorted_usec_list_t *sul);

void
saiv_watch_schedule(void);

void
saiv_try_spawn(void);

void
saiv_vm_left_empty(saiv_vm_t *vm);

saiv_vm_t *
saiv_find_vm(const char *name);

saiv_plat_t *
saiv_vm_name_is_ours(struct sai_virt *virt, const char *name, int *idx);

int
saiv_vm_adopt(struct sai_virt *virt, saiv_plat_t *vp, const char *name,
	      int idx);

/* v-mem.c */

int
saiv_proc_kib(const char *path, const char * const *keys, uint64_t *vals,
	      int count);

void
saiv_mem_load(void);

void
saiv_mem_sample(saiv_vm_t *vm);

int
saiv_mem_fits(saiv_plat_t *vp);

/* v-mac.c */

int
saiv_vm_mac(const struct sai_virt *virt, const saiv_vm_t *vm, int nic,
	    uint8_t mac[6]);

/* v-token.c */

int
saiv_vm_token_new(saiv_vm_t *vm);

void
saiv_vm_token_load(saiv_vm_t *vm);

void
saiv_vm_token_save(const saiv_vm_t *vm);

void
saiv_vm_token_forget(const saiv_vm_t *vm);

void
saiv_vms_tell_server(saiv_server_link_t *g);

void
saiv_vms_tell_servers(void);

void
saiv_vms_note_events(const sai_platform_pending_tasks_t *pt);

#endif
