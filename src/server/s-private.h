/*
 * Sai server definitions src/server/private.h
 *
 * Copyright (C) 2019 - 2020 Andy Green <andy@warmcat.com>
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation:
 *  version 2.1 of the License.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 *
 *  You should have received a copy of the GNU Lesser General Public
 *  License along with this library; if not, write to the Free Software
 *  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston,
 *  MA  02110-1301  USA
 */

#include "../common/include/private.h"
#include <sqlite3.h>
#include <sys/stat.h>

#define SAI_EVENTID_LEN 32
#define SAI_TASKID_LEN 64

/*
 * Ad-hoc interactive shell session ids (com.warmcat.sai.openshell et al):
 * the browser mints one when opening the shell and reuses it in ptydata /
 * closeshell; the server mints the same kind when the browser supplied
 * none.  Same shape as an event id: 32 hex chars.
 */
#define SAI_SHELLID_LEN 32

/*
 * The most idle tasks ("lanes") a .sai.json configuration can ask for on each
 * platform
 */
#define SAI_IDLE_LANES_MAX 16

/*
 * The most keys sai-server accepts notifications signed with, trusted and
 * untrusted together.  A notification's signature is checked against each of
 * them as it arrives, see s-notification.c.
 */
#define SAIS_NOTIFICATION_KEYS_MAX 8

/*
 * A key a notification may be signed with, and whether what the notifications
 * it signs tell us to build is trusted, see "Trusted and untrusted
 * notifications" in README.md.  key points into the pvo string, it isn't
 * NUL-terminated there.
 */
typedef struct sais_notification_key {
	const char		*key;
	size_t			len;
	char			untrusted;
} sais_notification_key_t;

struct sai_plat;

/* lws_wsmsg_ array for different sources */
enum {
	SAI_WEBSRV_PB__PROXIED_FROM_BUILDER,
	SAI_WEBSRV_PB__PROXIED_FROM_BUILDER_LR,
	SAI_WEBSRV_PB__LOGS,
	SAI_WEBSRV_PB__GENERATED,
	SAI_WEBSRV_PB__ACTIVITY,

	SAI_WEBSRV_PB__COUNT
};



typedef enum {
	SAI_DB_RESULT_OK,
	SAI_DB_RESULT_BUSY,
	SAI_DB_RESULT_ERROR,
} sai_db_result_t;

typedef struct sai_platm {
	lws_dll2_owner_t builder_owner;
	lws_dll2_owner_t subs_owner;
	lws_dll2_owner_t power_state_owner; /* sai_power_state_t */

	/* the list of well-known, configured resources */
	lws_dll2_owner_t resource_wellknown_owner; /* sai_resource_wellknown_t */

	/* Live PCON topology from sai-power */
	lws_dll2_owner_t power_controllers; /* sai_power_controller_t */

	sqlite3 *pdb;
	sqlite3 *pdb_auth;
} sais_t;

typedef struct sai_platform {
	struct lws_dll2		list;

	const char		*name;
	const char		*build;

	uint8_t			nondefault;

	/* build and name over-allocated here */
} sai_platform_t;

/*
 * The most a sai-web connection may have queued for it before we decide it
 * can't keep up and drop it
 */
#define SAIS_WEBSRV_BACKLOG_MAX		(5u * 1024u * 1024u)

/*
 * How old an event must be before its tasks are offered to builders, so the
 * git server has the pushed refs available by the time a builder fetches.
 * Tasks put in as NOT_READY_FOR_BUILD are let go after the same time.
 */
#define SAIS_NOTIFICATION_GRACE_SECS	1

typedef struct websrvss_srv {
	struct lws_ss_handle 		*ss;
	struct vhd			*vhd;

	struct lejp_ctx			ctx;
	struct lws_buflist2_owner	bl_srv_to_web;
	/*
	 * Reassembly of fragmented web -> server messages (eg, a taskclone
	 * carrying an edited build script), see websrvss_ws_rx()
	 */
	struct lws_buflist		*rx_reasm;
	unsigned int			viewers;

	struct lws_buflist2_owner	private_owners[SAI_WEBSRV_PB__COUNT];

	char				backlog_warned;
} websrvss_srv_t;

typedef struct sai_powering_up_plat {
	lws_dll2_t list;
	char name[256];
} sai_powering_up_plat_t;

typedef enum {
	SAIN_ACTION_INVALID,
	SAIN_ACTION_REPO_UPDATED
} sai_notification_action_t;

typedef struct {

	sai_event_t			e;
	sai_task_t			t;

	char				platbuild[4096];
	char				platname[96];
	char				explicit_platforms[2048];

	int				event_task_index;
	int				idle_lanes; /* per platform, this config */

	/*
	 * A casual task's elaboration, see sais_saifile_casual(): only this
	 * configuration on exactly this platform, whatever the saifile's
	 * own platform selection and branches say.  NULL for a push.
	 */
	const char			*only_taskname;
	const char			*only_platform;
	/* the first task's index in the event, for adding to an event */
	int				task_index_base;
	/* tasks created, or with dry, that would be */
	int				matched;

	struct lws_b64state		b64;
	char				*saifile;
	uint64_t			when;
	size_t				saifile_in_len;
	size_t				saifile_out_len;
	size_t				saifile_out_pos;
	size_t				saifile_in_seen;
	sai_notification_action_t	action;

	uint8_t				nondefault;
} sai_notification_t;


typedef struct sai_builder {
	sais_t c;
} saib_t;

struct vhd;

/* a pool sync connection's state, see s-pool.c */
typedef struct sais_pool_session sais_pool_session_t;
/* an inputs fetch connection's state, see s-inputs.c */
typedef struct sais_inputs_session sais_inputs_session_t;

/* an open pool db, shared by everything using it, see s-pool.c */
typedef struct sais_pool_db {
	lws_dll2_t		list;		/* vhd->pool_dbs */
	sqlite3			*pdb;
	int			refcount;
	unsigned int		live;		/* live entries */
	char			key[128];	/* "<repo>/<pool>" */
	char			repo[65];
	char			pool[33];
} sais_pool_db_t;

struct pss {
	struct vhd		*vhd;
	struct lws		*wsi;

	struct lws_spa		*spa;
	struct lejp_ctx		ctx;
	sai_notification_t	sn;
	struct lws_dll2		same; /* owner: vhd.builders */

	struct lws_buflist	*onward_reassembly;
	struct lws_buflist	*power_rx_cache;

	sqlite3			*pdb_artifact;
	/*
	 * What has arrived of an artifact and isn't in its blob yet, see
	 * sais_artifact_flush()
	 */
	uint8_t			*artifact_buf;
	size_t			artifact_buffered;

	sais_pool_session_t	*pool; /* it's a pool sync connection */
	sais_inputs_session_t	*inputs; /* it's an inputs fetch connection */

	lws_dll2_owner_t	platform_owner; /* sai_platform_t builder offers */
	lws_dll2_owner_t	task_cancel_owner; /* sai_platform_t builder offers */
	lws_dll2_owner_t	rebuild_owner;
	lws_dll2_owner_t	stay_owner;
	lws_dll2_owner_t	pcon_control_owner;
	lws_dll2_owner_t	openshell_owner;
	lws_dll2_owner_t	ptydata_owner;
	lws_dll2_owner_t	aft_owner; /* for statefully spooling artifact info */
	lws_dll2_owner_t	res_owner; /* sai_resource_requisition_t
					    * owner of resource objects related
					    * to this pss */
	lws_dll2_owner_t	res_pending_reply_owner; /* sai_resource_msg_t
							  * resource JSON return
							  * messages to builder */
	lws_dll2_owner_t	viewer_state_owner;
	lws_struct_args_t	a;
	struct lejp_ctx		ctx_power;

	/* link auth state: parse of the first ws message from the peer */
	struct lejp_ctx		auth_ctx;

	const char		*server_name;

	struct lwsac		*query_ac;
	struct lwsac		*logs_ac;
	lws_dll2_owner_t	issue_task_owner; /* list of sai_task_t */
	const sai_task_t	*one_task; /* only for browser */
	const sai_event_t	*one_event;
	lws_dll2_owner_t	query_owner;
	lws_dll2_t		*walk;

	sai_task_t		alloc_task;
	struct lwsac		*ac_alloc_task;
	char			alloc_repo[65]; /* repo_name of alloc_task */
	char			alloc_reason[160]; /* why the planner chose it */

	char			peer_ip[48];
	/* the VM token the link authenticated with, "" for the link-key */
	char			vm_token[SAI_VM_TOKEN_LEN + 1];
	/* the pending platforms report we last sent, heap, NUL-terminated */
	char			*last_power_report;
	/*
	 * Why we decided to drop the connection, if we did: see
	 * sais_pss_drop_why().  With the times and counts below, it's what the
	 * [DISCON] log line says when the connection closes.
	 */
	char			drop_why[256];
	/*
	 * The builder host whose plats came on this link, so we can still say
	 * which it was if a newer link from the same host took them over
	 */
	char			builder_host[128];

	lws_usec_t		us_established;
	lws_usec_t		us_last_rx;
	lws_usec_t		us_last_writeable;
	lws_usec_t		us_last_sample; /* see s-samples.c */
	uint64_t		rx_bytes;
	uint32_t		rx_msgs;
	uint32_t		writeables;

	int			task_index;
	int			log_cache_index;
	int			log_cache_size;
	int			authorized;
	int			specificity;
	unsigned long		expiry_unix_time;

	/*
	 * notification hmac information: an hmac of the notification with each
	 * of vhd->nkeys[], since we only know which key signed it when we see
	 * which one matches at the end.  Bit n of hmac_live is set while
	 * hmac[n] has to be destroyed.
	 */
	char			notification_sig[128];
	struct lws_genhmac_ctx	hmac[SAIS_NOTIFICATION_KEYS_MAX];
	uint8_t			hmac_live;
	enum lws_genhmac_types	hmac_type;
	char			our_form;

	uint64_t		first_log_timestamp;
	uint64_t		artifact_offset;
	uint64_t		artifact_length;
	/* the artifact's row, deleted if the upload doesn't complete */
	uint64_t		artifact_rowid;
	/* whose and which it is, to say in the task's log if it didn't */
	char			artifact_task_uuid[65];
	char			artifact_name[65];
	const char		*artifact_why;

	unsigned int		spa_failed:1;
	unsigned int		subsequent:1; /* for individual JSON */
	unsigned int		dry:1;
	unsigned int		frag:1;
	unsigned int		mark_started:1;
	unsigned int		wants_event_updates:1;
	unsigned int		announced:1;
	unsigned int		bulk_binary_data:1;
	unsigned int		is_power:1;
	unsigned int		link_authed:1;
	unsigned int		auth_secret_ok:1;
	/* it registered platforms, so it's a builder's main link */
	unsigned int		plats_seen:1;

	uint8_t			ovstate; /* SOS_ substate when doing overview */
};

typedef struct sais_plat {
	lws_dll2_t	list;
	const char	*plat;
	char		busy;
	int		pending_count;
	int		unmet_count;
	/*
	 * The part of pending_count builders outside sai-virt VMs may take:
	 * not untrusted events' tasks.  sai-power only powers on builders for
	 * a platform this has any of.
	 */
	int		trusted_count;
	lws_dll2_owner_t busy_builders; /* sai_busy_builder_t, in ac_plats */
	lws_dll2_owner_t events; /* sai_pending_event_t, in ac_plats */
} sais_plat_t;

/*
 * Server's record of a builder platform's idle task budget, see s-idle.c.  It's
 * kept by name, since it has to outlive the builder being disconnected.
 */
typedef struct sais_idle_budget {
	lws_dll2_t	list;		/* vhd->idle_budgets */
	lws_usec_t	debt_us;	/* rest owed before the next slice */
	lws_usec_t	last_tick;
	lws_usec_t	period_start;	/* 0, or when its slices began */
	unsigned int	share;		/* % of idle time for idle tasks */
	unsigned int	instances;	/* concurrent idle tasks */
	unsigned int	slice_secs;
	char		name[96];	/* builder.platform, as sai_plat_t .name */
	char		platform[96];
} sais_idle_budget_t;

/* a platform on an event whose lanes are the ones to run for its ref */
typedef struct sais_idle_host {
	lws_dll2_t	list;		/* vhd->idle_hosts */
	char		event_uuid[33];
	char		platform[96];
	int		free_lanes;	/* lanes not running a slice */
} sais_idle_host_t;

/*
 * A task that failed in the previous event on the same repo and ref, and
 * platform: the one like it in the current event goes first, see s-task.c
 */
typedef struct sais_failed_task {
	lws_dll2_t	list;
	/* over-allocated */
	const char	*taskname;
} sais_failed_task_t;

/* the demands the planner works in, see s-planner.c */
#define SAIS_PLAN_RUNGS		12
#define SAIS_PLAN_CAP_RING	64	/* newest rows kept to add up those that ran together */
extern const int sais_plan_ladder[SAIS_PLAN_RUNGS];

/*
 * What the planner knows about a kind of machine, from the metrics rows of
 * the steps that ran on it: see s-planner.c for how it's read and what it
 * decides.  Normally a machine is its own basis, and the two have the same
 * name.  The VMs sai-virt spawns from one basis image are the same machine
 * over again, with the same cores and memory, under slot names that come
 * and go, sai-vm-<basis>-<n>: they share one basis, so each is planned from
 * what all of them have shown, while each carries its own load, see
 * sais_hardware_t.
 */
typedef struct sais_basis {
	lws_dll2_t		list;		/* vhd->basis_owner */
	char			name[96];	/* sais_hardware_basis_name() */

	/*
	 * Its curve, per load bucket: the rows filed there; the most cores it
	 * was seen keeping busy at once there, x1000, which each row sets a
	 * floor under, so the most is nearest the truth; and the cpu those
	 * rows burned against the reference work they got done with it, us,
	 * whose ratio is what a unit of work costs the machine at that load,
	 * each row's being a measure of its own run, so the mean is nearest
	 * the truth.  See sais_plan_deliver().
	 */
	int			n[SAIS_PLAN_RUNGS];
	int			busy[SAIS_PLAN_RUNGS];
	uint64_t		cpu[SAIS_PLAN_RUNGS];
	uint64_t		ref[SAIS_PLAN_RUNGS];
	char			curve_loaded;
	/* the most cores it was seen delivering at once, x1000, 0 unknown */
	int			cap_x1000;
	/*
	 * The newest rows, to add up those that ran together.  Shared by the
	 * machines of the basis, so it turns over that much faster, and each
	 * row says which machine it ran on: only rows from the same machine
	 * ran together, two VMs' steps at once aren't one machine's cores.
	 */
	struct {
		lws_usec_t	start, end;
		int		rate;		/* cores x1000 it kept busy */
		char		hw[96];		/* the machine, sais_hardware_t.name */

	}			ring[SAIS_PLAN_CAP_RING];
	int			ring_next;
	int			ceiling;	/* the most demand it may carry, 0 no limit */
	int			hurt_load;	/* a load that hurt it, -1 never */
	char			hurt[24];	/* how: "ran out of memory" */
	uint64_t		mem_typ;	/* what a step typically peaks at on it */
} sais_basis_t;

/*
 * The platforms that run on one machine, see s-hardware.c.  Whatever runs on
 * any of them takes cpu, memory and disk from the others.  They're grouped by
 * the hardware name their builder gives, which is how the machine is known
 * everywhere: in the logs, and on the web so the platforms that share a
 * machine can be seen to.
 *
 * The machine's load is the demand of the steps in flight on all its
 * platforms, see sai_uuid_list_t.demand, and its load integral, demand x us
 * since the server started, lets a step's mean load over its run be found
 * when its row lands.  What the machine is like, its curve and the rest, is
 * its basis's: see sais_basis_t.
 */
typedef struct sais_hardware {
	lws_dll2_t		list;		/* vhd->hardware_owner */
	struct vhd		*vhd;
	char			name[96];	/* sai_plat_t.hardware */
	sais_basis_t		*basis;		/* what it's like, never NULL */

	int			load;		/* demand in flight now */
	int			load_idle;	/*   ... of which idle slices */
	lws_usec_t		load_since;
	uint64_t		load_integral;	/* demand x us */

	/* so a step's wait is logged once */
	char			wait_task[65];
	int			wait_step;
	/* so a step's memory floor is logged once */
	char			floor_task[65];
	int			floor_step;
	/* so a start that the builder refused isn't logged again unchanged */
	char			start_task[65];
	int			start_step;
	int			start_demand;
	int			start_load;
} sais_hardware_t;

/* sai_plat_t.plan_state: what the planner is doing with a platform's machine */
enum {
	SAIS_PLAN_STATE_FREE,
	SAIS_PLAN_STATE_WAITING,	/* a step of its waits for the machine's load to drop */
};

/* what the planner decided for a step, see sais_planner_plan_step() */
typedef struct sais_plan {
	char			key[65];	/* the metrics key, or empty */
	char			step_hash[65];
	int			demand;		/* what it counts as on its machine */
	int			own;		/* the cores it can use, x1000 */
	uint64_t		work_us;	/* its work, us of a core, 0 unknown */
	lws_usec_t		wall_us;	/* how long it should take, 0 unknown */
	char			wait;		/* don't start it yet */
} sais_plan_t;

typedef struct sai_shell_session {
	lws_dll2_t	list;
	char		task_uuid[65];
	char		builder_name[96];
	lws_dll2_owner_t ptydata_owner;
} sai_shell_session_t;

struct vhd {
	struct lws_context	*context;
	struct lws_vhost	*vhost;

	sais_t			server;

	struct lws_ss_handle	*h_ss_websrv; /* server */

	/* pss lists */
	struct lws_dll2_owner	builders;
	struct lws_dll2_owner	sai_powers;
	lws_dll2_owner_t	vms; /* sai_virt_vm_t, see s-vm.c */
	struct lws_dll2_owner	pending_plats;
	lws_dll2_owner_t	powering_up_list; /* sai_powering_up_plat_t */
	lws_dll2_owner_t	shell_sessions; /* sai_shell_session_t */

	/* the planner's plan, see s-plan.c */
	sai_plan_t		plan;		/* what sai-web is sent */
	struct lwsac		*plan_ac;	/* it and its working lists */
	struct lwsac		*plan_ac_ev;	/* the events it refers to */
	lws_dll2_owner_t	plan_ests;	/* sais_plan_est_t */
	lws_dll2_owner_t	plan_prevfails;	/* sais_plan_prevfail_t */
	lws_sorted_usec_list_t	sul_plan;	/* coalesced recompute */
	lws_sorted_usec_list_t	sul_plan_tick;	/* while something runs */
	lws_sorted_usec_list_t	sul_plan_send;	/* rate-limited broadcast */
	lws_usec_t		plan_made;	/* when it was last computed */
	lws_usec_t		plan_sent;
	char			plan_dirty;
	char			plan_unsent;

	struct lwsac		*ac_plats;

	const char		*sqlite3_path_lhs;
	sqlite3			*pdb_metrics;
	lws_sorted_usec_list_t	sul_metrics_migrate; /* see s-metrics.c */
	sqlite3			*pdb_samples;	/* see s-samples.c */
	lws_sorted_usec_list_t	sul_samples_prune;
	lws_dll2_owner_t	hardware_owner; /* sais_hardware_t, s-hardware.c */
	lws_dll2_owner_t	basis_owner;	/* sais_basis_t, s-hardware.c */

	lws_dll2_owner_t	sqlite3_cache; /* sais_sqlite_cache_t */
	lws_dll2_owner_t	tasklog_cache;
	lws_sorted_usec_list_t	sul_logcache;
	lws_sorted_usec_list_t	sul_central; /* background task allocation sul */
	lws_sorted_usec_list_t	sul_activity; /* activity broadcast sul */
	lws_sorted_usec_list_t	sul_list_builders; /* see sais_list_builders() */
	lws_sorted_usec_list_t	sul_pending_plats; /* see sais_platforms_with_tasks_pending() */
	lws_sorted_usec_list_t	sul_occupation; /* see s-occupation.c */
	lws_dll2_owner_t	next_owner; /* sais_next_t, s-occupation.c */
	lws_sorted_usec_list_t	sul_gc_events; /* incremental GC of deleted events */
	char			gc_events_cursor[33]; /* last deleted event GC'd */
	lws_sorted_usec_list_t	sul_event_db_limit; /* see s-event-db-limit.c */

	/* problems, see s-problems.c */
	lws_dll2_owner_t	problems_queue; /* runs to read */
	lws_sorted_usec_list_t	sul_problems;
	int64_t			problems_scan_created; /* scan's next event */
	char			problems_scan_uuid[33];
	char			problems_scanning;
	lws_sorted_usec_list_t	sul_watcher; /* generic async service watcher sul */
 
	lws_dll2_owner_t	watcher_services; /* sai_watcher_service_t from config */

	/* findings, see s-findings.c */
	const char		*findings_notify; /* mail new findings to */
	const char		*findings_from;
	const char		*findings_url; /* sai-web, for links in mail */
	lws_usec_t		findings_last_retry;
	char			findings_reset_done;

	/* pools, see s-pool.c */
	lws_dll2_owner_t	pool_dbs; /* sais_pool_db_t, open pool dbs */
	lws_dll2_owner_t	pool_conns; /* pss of pool sync connections */
	lws_dll2_owner_t	inputs_conns; /* pss of inputs fetches */

	/* idle tasks, see s-idle.c */
	lws_dll2_owner_t	idle_budgets; /* sais_idle_budget_t */
	lws_dll2_owner_t	idle_hosts; /* sais_idle_host_t in ac_idle_hosts */
	struct lwsac		*ac_idle_hosts;
	lws_usec_t		idle_hosts_refreshed;
	char			idle_hosts_stale;

	lws_usec_t		last_check_abandoned_tasks;

	/* "notification-key" and "notification-keys-untrusted" */
	sais_notification_key_t	nkeys[SAIS_NOTIFICATION_KEYS_MAX];
	int			nkeys_count;
	const char		*link_key; /* fleet secret builders / sai-power auth with */
	const char		*websrv_sockpath; /* control link uds we serve */
	unsigned int		task_abandoned_timeout_mins;
	/*
	 * The event dbs may use up to this much disk, 0 means no limit.  Over
	 * it, the oldest events' dbs are deleted, see s-event-db-limit.c
	 */
	uint64_t		event_db_limit;

	/*
	 * Only honor the X-Forwarded-For header for source_ip attribution when
	 * the operator explicitly set "trust-x-forwarded-for" in the vhost pvo
	 * (i.e. sai-server is behind a trusted reverse proxy).  Default off:
	 * use the real peer address, since XFF is trivially spoofable otherwise.
	 */
	unsigned int		trust_xff:1;

	unsigned int		browser_viewer_count;
	unsigned int		viewers_are_present:1;
};

extern const struct lws_protocols protocol_ws, protocol_ws_power;

int
sai_notification_file_upload_cb(void *data, const char *name,
				const char *filename, char *buf, int len,
				enum lws_spa_fileupload_states state);

int
sai_sq3_event_lookup(sqlite3 *pdb, uint64_t start, lws_struct_args_cb cb, void *ca);

int
sai_sql3_get_uint64_cb(void *user, int cols, char **values, char **name);

/*
 * Say something in a task's own log, as the server.  Used where we decide a
 * task's fate and the builder either cannot say why or is already gone.
 */
int
sais_task_logf(struct vhd *vhd, const char *task_uuid, const char *fmt, ...)
	LWS_FORMAT(3);
/* write out the logs being held, eg, before creating a new run of a task */
void
sais_logcache_flush(struct vhd *vhd);

int
sais_validate_id(const char *id, int reqlen);

int
sais_buflist_append_bounded(struct lws_buflist **head, const uint8_t *buf,
			    size_t len, size_t cap);

int
sais_watcher_url_matches(const sai_watcher_service_t *s, const char *url);

int
saiw_ws_json_tx_browser(struct vhd *vhd, struct pss *pss, uint8_t *buf, size_t bl);

int
sais_ws_json_rx_builder(struct vhd *vhd, struct pss *pss, uint8_t *buf, size_t bl, unsigned int ss_flags);

void
sais_list_builders(struct vhd *vhd);

void
sais_eventchange(struct lws_ss_handle *h, const char *event_uuid, int state);

void
sais_taskchange(struct lws_ss_handle *h, const char *task_uuid, int state);

int
lws_struct_map_set(const lws_struct_map_t *map, char *u);

void
sai_task_uuid_to_event_uuid(char *event_uuid33, const char *task_uuid65);

int
sais_ws_json_tx_builder(struct vhd *vhd, struct pss *pss);

void
sais_builder_queue_viewer_state(struct pss *pss, int viewers);

int
sais_subs_request_writeable(struct vhd *vhd, const char *task_uuid);

void
sais_central_cb(lws_sorted_usec_list_t *sul);

void
sais_activity_cb(lws_sorted_usec_list_t *sul);

void
sais_central_gc_deleted_events_cb(lws_sorted_usec_list_t *sul);

/* s-problems.c */

void
sais_problems_queue(struct vhd *vhd, const char *task_uuid, int run, int scan);

void
sais_problems_scan_start(struct vhd *vhd);

void
sais_problems_cb(lws_sorted_usec_list_t *sul);

void
sais_problems_rescan_cb(lws_sorted_usec_list_t *sul);

void
sais_problems_forget_task(struct vhd *vhd, sqlite3 *pdb, const char *task_uuid);

void
sais_problems_forget_event(struct vhd *vhd, const char *event_uuid);

void
sais_problems_destroy(struct vhd *vhd);

void
sais_event_db_limit_cb(lws_sorted_usec_list_t *sul);

sai_db_result_t
sais_task_clear_build_and_logs(struct vhd *vhd, const char *task_uuid, int from_rejection);
sai_db_result_t
sais_task_rebuild_last_step(struct vhd *vhd, const char *task_uuid);
 
void
sais_watcher_cb(lws_sorted_usec_list_t *sul);
 
int
sais_config_watchers(struct vhd *vhd, const char *config_dir);

int
sais_task_cancel(struct vhd *vhd, const char *task_uuid, int erase, int killed);

int
sais_allocate_task(struct vhd *vhd, struct pss *pss, sai_plat_t *cb,
		   const char *cns_name);

/*
 * A task row that isn't its uuid's latest run is marked deleted: nonzero if so
 */
int
sais_check_and_fix_stale_task(sqlite3 *pdb, sai_task_t *t);

/*
 * The tasks that failed on the platform in the previous event of e's repo and
 * ref, as sais_failed_task_t in *owner, allocated in *ac.  No rows is fine.
 */
void
sais_prev_event_failures(struct vhd *vhd, const sai_event_t *e,
			 const char *esc_plat, lws_dll2_owner_t *owner,
			 struct lwsac **ac);

int
sais_create_and_offer_task_step(struct vhd *vhd, const char *task_uuid);

int
sais_set_task_state(struct vhd *vhd, const char *task_uuid, sai_event_state_t state,
		    uint64_t started, uint64_t duration);

int
sais_task_pause(struct vhd *vhd, const char *task_uuid);

/* gated tasks, see s-gate.c */

sai_event_state_t
sais_task_gate_state(sqlite3 *pdb, const char *task_uuid, char *after_name,
		     size_t after_name_len);

void
sais_task_gate_release(struct vhd *vhd, const char *task_uuid);

void
sais_task_gate_reset_after(struct vhd *vhd, const char *task_uuid, int fresh);

int
sais_task_gates_resolve(struct vhd *vhd, const char *event_uuid);

/* fetching a gated task's inputs, see s-inputs.c */

int
sais_inputs_hello(struct vhd *vhd, struct pss *pss,
		  const sai_pool_hello_t *hello);

int
sais_inputs_tx(struct vhd *vhd, struct pss *pss);

void
sais_inputs_session_destroy(struct vhd *vhd, struct pss *pss);

int
sais_bind_task_to_builder(struct vhd *vhd, const char *builder_name,
			  const char *builder_uuid, const char *task_uuid);

int
sais_websrv_broadcast_REQUIRES_LWS_PRE(struct lws_ss_handle *hsrv,
				       lws_wsmsg_info_t *info);

int
sql3_get_integer_cb(void *user, int cols, char **values, char **name);

sai_resource_wellknown_t *
sais_resource_wellknown_by_name(sais_t *sais, const char *name);

void
sais_resource_wellknown_remove_pss(sais_t *sais, struct pss *pss);

void
sais_resource_check_if_can_accept_queued(sai_resource_wellknown_t *wk);

sai_resource_requisition_t *
sais_resource_lookup_lease_by_cookie(sais_t *sais, const char *cookie);

void
sais_resource_destroy_queued_by_cookie(sais_t *sais, const char *cookie);

void
sais_resource_rr_destroy(sai_resource_requisition_t *rr);

void
sais_platforms_with_tasks_pending(struct vhd *vhd);

void
sais_add_pending_plat(struct vhd *vhd, const char *name, int count, int unmet);

void
sais_idle_plat_update(struct vhd *vhd, const sai_plat_t *build);

void
sais_idle_destroy(struct vhd *vhd);

void
sais_idle_add_pending_plats(struct vhd *vhd);

int
sais_idle_allocate(struct vhd *vhd, struct pss *pss, sai_plat_t *sp);

void
sais_idle_slice_ended(struct vhd *vhd, sqlite3 *pdb, const char *task_uuid);

void
sais_idle_slice_overran(struct vhd *vhd, const char *task_uuid);

void
sais_idle_declined(struct vhd *vhd, sai_plat_t *sp, const char *task_uuid);

void
sais_idle_builder_gone(struct vhd *vhd, sai_plat_t *sp);

int
sais_pool_hello(struct vhd *vhd, struct pss *pss, const sai_pool_hello_t *hello);

int
sais_pool_rx(struct vhd *vhd, struct pss *pss, const uint8_t *buf, size_t len);

int
sais_pool_tx(struct vhd *vhd, struct pss *pss);

void
sais_pool_session_destroy(struct pss *pss);

void
sais_findings_received(struct vhd *vhd, sais_pool_db_t *db, const char *sub,
		       size_t sub_len, const char *name, size_t name_len,
		       const uint8_t *data, size_t len, const char *hash,
		       const char *platform);

void
sais_findings_set(struct vhd *vhd, const char *repo, const char *pool,
		  const char *group, const char *op);

void
sais_findings_notify_retry(struct vhd *vhd);

sais_pool_db_t *
sais_pool_db_get(struct vhd *vhd, const char *repo, const char *pool);

void
sais_pool_db_put(sais_pool_db_t *db);

int
sais_pool_log_entry(sais_pool_db_t *db, int ns, const char *sub,
		    size_t sub_len, const char *name, size_t name_len,
		    const uint8_t *blob, size_t len);

sai_plat_t *
sais_builder_from_uuid(struct vhd *vhd, const char *hostname);
sai_plat_t *
sais_builder_from_host(struct vhd *vhd, const char *host);

void
sais_builder_disconnected(struct vhd *vhd, struct lws *wsi);

/* reset what the last sai-server left with builders, at startup */
void
sais_tasks_lost_to_restart(struct vhd *vhd);

void
sais_set_builder_power_state(struct vhd *vhd, const char *name, int up, int down);

int
sql3_get_string_cb(void *user, int cols, char **values, char **name);

int
sais_is_task_inflight(struct vhd *vhd, sai_plat_t *build, const char *uuid,
		      sai_uuid_list_t **hit);

int
sais_add_to_inflight_list_if_absent(struct vhd *vhd, sai_plat_t *sp,
				    const char *uuid, int idle);

void
sais_inflight_entry_destroy(sai_uuid_list_t *ul);
void
sais_prune_inflight_list(struct vhd *vhd);

sai_db_result_t
sais_plat_reset(struct vhd *vhd, const char *event_uuid, const char *platform);

sai_db_result_t
sais_event_delete(struct vhd *vhd, const char *event_uuid);

sai_db_result_t
sais_event_reset(struct vhd *vhd, const char *event_uuid);

sai_db_result_t
sais_event_clone_task(struct vhd *vhd, const sai_browse_rx_taskclone_t *tc);

sai_db_result_t
sais_event_casual_task(struct vhd *vhd, const sai_casualtask_t *ct,
		       sai_casualresult_t *res);

int
sais_event_scratch_push(struct vhd *vhd, const sai_event_t *e);

int
sais_saifile_casual(struct vhd *vhd, const sai_event_t *e, const char *saifile,
		    size_t len, const char *taskname, const char *platform,
		    int index_base, int dry);

void
sais_casualresult(struct lws_ss_handle *hsrv, const sai_casualresult_t *res);

int
sais_push_record(struct vhd *vhd, const char *repo_name, const char *ref,
		 const char *hash, const char *saifile, size_t saifile_len,
		 int untrusted);

int
sais_push_lookup(struct vhd *vhd, const char *repo_name, const char *ref,
		 char *hash, size_t hash_len, int *untrusted);

int
sais_event_untrusted(struct vhd *vhd, const char *uuid);

void
sais_notification_hmacs_destroy(struct pss *pss);

int
sais_task_build_step_count(const char *build);

int
sais_task_insert(struct lws_context *cx, sqlite3 *pdb, sai_event_t *e,
		 sai_task_t *t, int uid);

int
sai_detach_builder(struct lws_dll2 *d, void *user);

int
sai_detach_resource(struct lws_dll2 *d, void *user);

int
sai_destroy_resource_wellknown(struct lws_dll2 *d, void *user);

int
sai_pcon_destroy_cb(struct lws_dll2 *d, void *user);

void
sais_server_destroy(struct vhd *vhd, sais_t *server);

/* s-metrics.c: the build_metrics db */

void
sais_get_task_metrics_estimates(struct vhd *vhd, sai_task_t *task,
				const char *builder_name, int step,
				int *steps_known);

const char *
sais_task_step_text(const char *build, int build_step, size_t *len);

int
sais_task_step_hash(char *hex, size_t hex_len, const char *build,
		    int build_step);

int
sais_metrics_rekey(struct vhd *vhd, sai_build_metric_t *m);
sai_task_t *
sais_metrics_row_task(struct vhd *vhd, const char *task_uuid,
		      struct lwsac **ac);

void
sais_metrics_destroy(struct vhd *vhd);

/* s-samples.c: the samples db, what machines and steps were measured doing */

int
sais_samples_db_init(struct vhd *vhd);

void
sais_sample_arrived(struct vhd *vhd, struct pss *pss, sai_sample_t *sample);

void
sais_samples_destroy(struct vhd *vhd);

/* s-vm.c */

sai_virt_vm_t *
sais_vm_by_token(struct vhd *vhd, const char *token);

int
sais_vm_plat_name_ok(struct vhd *vhd, const char *token, const char *name);

sai_virt_vm_t *
sais_vm_of_plat(struct vhd *vhd, const sai_plat_t *sp, char *gone);

void
sais_vm_bind(struct vhd *vhd, sai_virt_vm_t *vm, const char *task_uuid);

int
sais_vm_list_rx(struct vhd *vhd, const sai_virt_vms_t *l);

void
sais_vm_destroy(struct vhd *vhd);

/* s-planner.c: decides how a step runs from its metrics */

void
sais_planner_plan_step(struct vhd *vhd, sai_plat_t *sp, sai_task_t *task,
		       int build_step, sais_plan_t *plan);

int
sais_planner_room(struct vhd *vhd, sai_plat_t *sp, int for_idle);

/* the steps on the machine have had their shares of it for dt */
void
sais_plan_account(struct vhd *vhd, sais_hardware_t *hw, lws_usec_t dt);

/* what the machine is delivering to what's on it now, cores x1000 */
int
sais_plan_delivered(struct vhd *vhd, const sais_hardware_t *hw);

/* "5.6" from 5600 */
const char *
sais_plan_fmt_cores(char *buf, size_t len, int x1000);

void
sais_planner_row_annotate(struct vhd *vhd, sai_build_metric_t *m);

void
sais_planner_metric_arrived(struct vhd *vhd, const sai_build_metric_t *m);

void
sais_planner_task_ended(struct vhd *vhd, const char *task_uuid, int failed);
void
sais_planner_task_oom(struct vhd *vhd, sai_plat_t *sp, const char *task_uuid);
int
sais_planner_task_timeout(struct vhd *vhd, sai_plat_t *sp,
			  const char *task_uuid, int build_step);

/* s-hardware.c */

sais_hardware_t *
sais_hardware_find(struct vhd *vhd, const char *name);

/* the name of the basis a machine of this hardware name belongs to */
void
sais_hardware_basis_name(const char *hardware, char *basis, size_t len);

void
sais_hardware_attach(struct vhd *vhd, sai_plat_t *sp);

void
sais_hardware_touch(struct vhd *vhd, sais_hardware_t *hw);

void
sais_hardware_kick(struct vhd *vhd, sais_hardware_t *hw);

void
sais_hardware_step_started(struct vhd *vhd, sai_plat_t *sp,
			   sai_uuid_list_t *ul, int step,
			   const sais_plan_t *plan);

int
sais_hardware_step_load(struct vhd *vhd, sai_plat_t *sp,
			const sai_uuid_list_t *ul);

void
sais_hardware_step_ended(struct vhd *vhd, sai_plat_t *sp, sai_uuid_list_t *ul);

void
sais_hardware_plat_gone(struct vhd *vhd, sai_plat_t *sp);

void
sais_hardware_plat_state(const sai_plat_t *sp, int *state, char *info,
			 size_t info_len);

void
sais_hardware_describe(const sai_plat_t *sp, char *info, size_t info_len);

void
sais_hardware_destroy(struct vhd *vhd);

/* s-plan.c: what each platform runs next, and when events should finish */

/* something changed: recompute the plan soon */
void
sais_plan_schedule(struct vhd *vhd);
/* a metrics row landed: what we thought its task would take is stale */
void
sais_plan_metric_arrived(struct vhd *vhd, const sai_build_metric_t *m);
/*
 * The next task for sp from the plan, into pss->alloc_task like
 * sais_task_pending(): 0 and the task, or nonzero when the plan has nothing
 * startable for it
 */
int
sais_plan_next_task(struct vhd *vhd, struct pss *pss, sai_plat_t *sp,
		    const char *platform, const char *only);
void
sais_plan_destroy(struct vhd *vhd);

int
sais_task_cancel(struct vhd *vhd, const char *task_uuid, int erase, int killed);

/*
 * flags for sais_task_stop_on_builders(): the step is killed (and ends as a
 * failure, not as cancelled), the task will go on from a later step so the
 * builder keeps its job dir and the task stays bound to it, the builder
 * erases the job dir once the step has stopped
 */
#define SAIS_STOP_KILLED	(1u << 0)
#define SAIS_STOP_RESUME	(1u << 1)
#define SAIS_STOP_ERASE		(1u << 2)

int
sais_task_stop_on_builders(struct vhd *vhd, const char *task_uuid,
			   unsigned int flags);

/* see s-occupation.c */

uint64_t
sais_occupation_until(const sai_plat_t *sp);
void
sais_occupation_cb(lws_sorted_usec_list_t *sul);
void
sais_occupation_next_held(struct vhd *vhd, const char *task_uuid, int step);
void
sais_occupation_next_offered(struct vhd *vhd, const char *task_uuid, int step);
void
sais_occupation_next_refused(struct vhd *vhd, const char *task_uuid, int step,
			     int reason);
void
sais_occupation_next_forget(struct vhd *vhd, const char *task_uuid);
void
sais_occupation_destroy(struct vhd *vhd);

sai_db_result_t
sais_task_clear_build_and_logs(struct vhd *vhd, const char *task_uuid, int from_rejection);

sai_db_result_t
sais_task_remove_all_tries(struct vhd *vhd, const char *task_uuid);

sai_db_result_t
sais_task_rebuild_last_step(struct vhd *vhd, const char *task_uuid);

void
sais_pss_drop_why(struct pss *pss, const char *fmt, ...) LWS_FORMAT(2);

void
sais_conn_closed_log(struct vhd *vhd, struct pss *pss, struct lws *wsi);

void
sais_artifact_upload_end(struct vhd *vhd, struct pss *pss);

int
sais_power_rx(struct vhd *vhd, struct pss *pss, uint8_t *buf,
	      size_t bl, unsigned int ss_flags);

void
sais_plat_find_jobs_cb(lws_sorted_usec_list_t *sul);

/*
 * sp->busy, what the builder's last refusal of an offer means we may offer it
 * until it reintroduces itself, which it does when one of its steps ends.
 *
 * A refused new task leaves it able to take the next steps of the tasks it
 * started: it refused the new one to keep their slots for them.  Those steps
 * may be held back by the planner and offered again later, when a step on the
 * machine ends, see s-task.c.  If the busy stopped that, a builder with
 * nothing running would never reintroduce itself, and the task would wait for
 * its job dir occupation to run out, then fail.
 *
 * A refused step of a task it started gets nothing more offered, or the step
 * would be offered again each time the refusal took its load off the machine.
 */

enum {
	SAIS_BUSY_NO,
	SAIS_BUSY_NEW,	/* refused a new task: its started tasks' steps go on */
	SAIS_BUSY_ALL,	/* refused a step of a task it started: nothing */
};

void
sais_plat_busy(sai_plat_t *sp, char set);

void
sais_websrv_broadcast_buflist(struct lws_ss_handle *hsrv, struct lws_buflist **bl);

int
sais_metrics_db_init(struct vhd *vhd);

int
sais_metrics_db_prune(struct vhd *vhd, const sai_build_metric_t *m);

int
sais_power_tx(struct vhd *vhd, struct pss *pss, uint8_t *buf, size_t bl);

/* s-helpers.c */

/* UTC now in us: a run's log datum */
uint64_t
sais_utc_us(void);
