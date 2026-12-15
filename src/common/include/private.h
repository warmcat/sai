/*
 * Sai - ./src/common/include/private.h
 *
 * Copyright (C) 2019 - 2025 Andy Green <andy@warmcat.com>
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
 *
 * structs common across the various different sai daemons and tools
 */

#include <libwebsockets.h>

/*
 * lws made lejp '#' to-end-of-line comments opt-in (LEJP_FLAG_FEAT_COMMENTS);
 * .sai.json and the /etc/sai conf files document comment support, so opt
 * their parsers in.  Older lws accepted comments unconditionally.
 */
#if defined(LEJP_FLAG_FEAT_COMMENTS)
#define sai_lejp_enable_comments(_ctx) ((_ctx)->flags |= LEJP_FLAG_FEAT_COMMENTS)
#else
#define sai_lejp_enable_comments(_ctx) do { (void)(_ctx); } while (0)
#endif

#if defined(WIN32)
#define HAVE_STRUCT_TIMESPEC
#endif

//#include <sai_config_private.h>

#if defined(__linux__)
#define UDS_PATHNAME_LOGPROXY "@com.warmcat.com.saib.logproxy"
#define UDS_PATHNAME_RESPROXY "@com.warmcat.com.saib.resproxy"
#else
#define UDS_PATHNAME_LOGPROXY "/var/run/com.warmcat.com.saib.logproxy"
#define UDS_PATHNAME_RESPROXY "/var/run/com.warmcat.com.saib.resproxy"
#endif

/*
 * The sai-web <-> sai-server ss control link ("websrv").  The link is
 * admin-equivalent (eventdelete, taskreset, taskclone...), so it should be
 * served on a path-based unix socket that filesystem permissions gate: both
 * daemons take the path from the "sockpath" pvo in their lejp conf, which is
 * the single source of truth for it.
 *
 * Without a conf sockpath, both sides fall back to this abstract-namespace
 * name, which older confs relied on.  Any local uid can connect to an
 * abstract socket (F-015), so both daemons warn when they end up here.
 */
#define SAI_WEBSRV_UDS_DEFAULT "@com.warmcat.sai-websrv"

/*
 * Builders and sai-power daemons prove the fleet-wide link secret (conf
 * "link-key" on all three daemons) in the first ws message on their
 * connection to sai-server, before sai-server processes anything else from
 * them.  This is the schema name of that message.
 */
#define SAI_LINKAUTH_SCHEMA "com.warmcat.sai.linkauth"

/*
 * A VM sai-virt spawned has a token of its own, this many hex chars, that its
 * builder gives as the link auth secret in place of the fleet's link-key: see
 * "One event to a VM" in READMEs/README-sai-virt.md
 */
#define SAI_VM_TOKEN_LEN 64

#define SAI_BUILDER_INSTANCE_LIMIT 256

/*
 * sai-server and sai-web each hold their own connections to the same sqlite3
 * files (the events db and the per-event dbs).  Without a busy timeout, a
 * write that meets the other process's write lock fails at once with "database
 * is locked" and the data (eg, task log lines) is lost.  Wait this long for
 * the lock instead: writes are small, so contention is brief.
 */
#define SAI_SQLITE3_BUSY_TIMEOUT_MS 500
/*
 * ...except while a daemon sets up the shared events db's schema at startup.
 * Even when there's nothing to change, that takes the write lock, and the
 * other daemon may hold it for longer then, eg, sai-server recovering the db's
 * WAL when they were restarted together.  Failing there leaves the protocol
 * without a vhd, refusing everything until the next restart, so wait as long
 * as it takes within reason.
 */
#define SAI_SQLITE3_INIT_BUSY_TIMEOUT_MS 30000

struct sai_plat;
struct sai_builder;
struct saib_opaque_spawn;

typedef enum {
	SAIES_WAITING				= 0,
	SAIES_PASSED_TO_BUILDER			= 1,
	SAIES_BEING_BUILT			= 2,
	SAIES_SUCCESS				= 3,
	SAIES_FAIL				= 4,
	SAIES_CANCELLED				= 5,
	SAIES_BEING_BUILT_HAS_FAILURES		= 6,
	SAIES_DELETED				= 7,

	SAIES_NOT_READY_FOR_BUILD		= 8,
	SAIES_STEP_SUCCESS			= 9,
	SAIES_PAUSED				= 10,
	/*
	 * An idle task's slice that was stopped by the builder, either to make
	 * way for real work or because the slice ran its length.  It's not a
	 * failure, the lane just rests until the next slice.
	 */
	SAIES_YIELDED				= 11,
	/*
	 * A task whose configuration runs "after" another: it isn't offered
	 * to builders until that task has succeeded, see README-sai-json.md
	 */
	SAIES_GATED				= 12,
} sai_event_state_t;

enum {
	SAISPRF_TIMEDOUT		= 0x1000,
	SAISPRF_TERMINATED		= 0x2000,
	SAISPRF_EXIT			= 0x8000,
	SAISPRF_SIGNALLED		= 0x4000,
	/* with SAISPRF_TERMINATED: the builder stopped an idle task's slice */
	SAISPRF_YIELDED			= 0x10000,
	/* with SAISPRF_YIELDED: ... because it ran past the end of the slice */
	SAISPRF_OVERRAN			= 0x20000,
	/*
	 * the OOM killer took part of the step: its machine ran out of memory,
	 * which is the plan's doing, not the step's
	 */
	SAISPRF_OOM			= 0x40000,
};

typedef enum {
	SAIWS_QUEUED,
	SAIWS_ONGOING,
	SAIWS_FINISHED,
	SAIWS_FAILED
} sai_watcher_state_t;

typedef struct sai_watcher_rule {
	lws_dll2_t			list;
	const char			*label;
	const char			*prefix;
	const char			*suffix;
	const char			*anchor;
	const char			*json_path; /* optional lejp path for json payloads */
	
	uint8_t				final;
} sai_watcher_rule_t;

typedef struct sai_watcher_ui_rule {
	lws_dll2_t			list;
	const char			*label;
	const char			*key;
	int				warn_if_gt;
	int				fail_if_gt;
} sai_watcher_ui_rule_t;

typedef struct sai_watcher_service {
	lws_dll2_t			list;
	const char			*name;
	const char			*match;
	const char			*icon;
	const char			*auth_token_file; /* optional file with secret token */
	uint8_t				allow_private; /* accept private/loopback hosts */

	lws_dll2_owner_t		rules_owner; /* sai_watcher_rule_t */
	lws_dll2_owner_t		ui_owner;    /* sai_watcher_ui_rule_t */
} sai_watcher_service_t;

typedef struct sai_watcher {
	lws_dll2_t			list;
	char				service_name[32];
	char				event_hash[65];
	char				task_hash[65];
	char				url[256];
	char				metrics_json[2048]; /* scraped data */
	uint64_t			created;
	uint64_t			last_polled;
	int				state; /* sai_watcher_state_t */

	/* server side only: transient ptr to service def if available */
	const sai_watcher_service_t	*service;
	void				*vhd;
} sai_watcher_t;

typedef struct sais_sqlite_cache {
	lws_dll2_t			list;
	char				uuid[65];
	struct sqlite3			*pdb;
	lws_usec_t			idle_since;
	int				refcount;
} sais_sqlite_cache_t;

/* The top-level load report message from a builder */
typedef struct sai_active_task_info {
	lws_dll2_t			list;
	char				task_uuid[65];
	char				task_name[96];
	int				build_step;
	int				total_steps;
	unsigned int			est_peak_mem_kib;
	unsigned int			est_disk_kib;
	uint64_t			started;
	char				repo_name[64];
	char				git_hash[65];
	int				idle; /* an idle task's slice */
} sai_active_task_info_t;

typedef struct sai_active_shell {
	lws_dll2_t			list;
	char				task_uuid[65];
} sai_active_shell_t;

typedef struct sai_active_shells {
	lws_dll2_owner_t		shells;
} sai_active_shells_t;

typedef struct sai_load_report {
	lws_dll2_t			list; /* For queuing on sai_plat_server */
	char				builder_name[64];
	int				core_count;
	unsigned int			initial_free_ram_kib;
	unsigned int			reserved_ram_kib;
	unsigned int			initial_free_disk_kib;
	unsigned int			reserved_disk_kib;
	unsigned int			active_steps;
	unsigned int			cpu_percent;
	lws_dll2_owner_t		active_tasks;
} sai_load_report_t;

/*
 * What a machine and the steps running on it did over the last few seconds.
 *
 * Its builder sends one every SAIB_SAMPLE_US while it has steps running, see
 * b-sample.c, and sai-server keeps them, see s-samples.c.  They are what the
 * machine itself counted, not what anything was expected to use: how much of
 * its cpu was busy, and for each step, the cpu it burned, and how long it had
 * something that wanted to run and couldn't, for want of a cpu, of io, or of
 * memory.  So a step's samples in order are the shape of what it used over its
 * run, and the machine's are how much of it the steps on it kept busy.
 *
 * Everything counted is the amount in the interval the sample covers, not a
 * running total, so samples can be added up and a lost one is only a gap.
 * "have" says which of it could be measured where it ran: without the bit,
 * a 0 means nobody could say.
 */

#define SAI_SAMPLE_HAVE_CPU		(1 << 0) /* cpu time, or busy share */
#define SAI_SAMPLE_HAVE_STALL		(1 << 1) /* the _stall_us and _full_us */
#define SAI_SAMPLE_HAVE_IO		(1 << 2) /* rd_bytes, wr_bytes */
#define SAI_SAMPLE_HAVE_MEM		(1 << 3) /* mem_bytes, or mem_*_kib */

/* the most steps of one sample that are kept */
#define SAI_SAMPLE_MAX_STEPS		64

typedef struct sai_step_sample {
	lws_dll2_t			list;
	uint64_t			id;	/* sqlite's, autoincrement */
	uint64_t			unix_ms; /* server: its sample's */
	char				hardware[96]; /* server: its sample's */
	char				task_uuid[65];
	int				step;	/* from 1, as sai_build_metric_t */
	int				parallel; /* the SAI_PARALLEL it has */
	int				ms;	/* how much of its run this covers */
	int				have;	/* SAI_SAMPLE_HAVE_ */
	uint64_t			cpu_us;	/* cpu time it used */
	/* how long something in it was held up for want of each */
	uint64_t			cpu_stall_us;
	uint64_t			io_stall_us;
	uint64_t			mem_stall_us;
	uint64_t			rd_bytes; /* read from, written to disk */
	uint64_t			wr_bytes;
	uint64_t			mem_bytes; /* charged to it at the end */
} sai_step_sample_t;

typedef struct sai_sample {
	lws_dll2_t			list;
	uint64_t			id;	/* sqlite's, autoincrement */
	/*
	 * When the interval ended, by sai-server's clock as the sample
	 * arrived: a builder's clock isn't to be relied on
	 */
	uint64_t			unix_ms;
	char				hardware[96]; /* server: sai_plat_t.hardware */
	int				ms;	/* how long the interval was */
	int				have;	/* SAI_SAMPLE_HAVE_ */
	int				cores;
	/* the share of all the cores' time spent each way, x1000 */
	int				busy_x1000;
	int				iowait_x1000;
	int				steal_x1000;
	/*
	 * How long something on the machine was held up for want of each,
	 * and for io and memory, how long everything was
	 */
	uint64_t			cpu_stall_us;
	uint64_t			io_stall_us;
	uint64_t			io_full_us;
	uint64_t			mem_stall_us;
	uint64_t			mem_full_us;
	uint64_t			mem_avail_kib;
	uint64_t			mem_total_kib;
	/*
	 * The steps running on the machine for anyone, and what their
	 * SAI_PARALLELs add up to: steps below is only this server's
	 */
	int				running;
	int				parallel;
	lws_dll2_owner_t		steps;	/* sai_step_sample_t */
} sai_sample_t;

/*
 * viewer state.
 * Sent from server -> builder.
 *
 * samples is nonzero from a server that understands sai_sample_t: one that
 * doesn't would drop the connection of a builder that sent it one.
 */
typedef struct sai_viewer_state {
	lws_dll2_t			list;        /* Not used, for schema mapping */
	unsigned int			viewers;
	unsigned int			samples;
} sai_viewer_state_t;

typedef struct {
	lws_dll2_owner_t		watchers;
} sai_watcher_conf_t;

typedef struct sai_platform_load {
       lws_dll2_t			list;        /* Not used, for schema mapping */
       char				platform_name[128];
       lws_dll2_owner_t			loads;
} sai_platform_load_t;


struct sai_nspawn;
struct sais_hardware;

typedef struct sai_plat sai_plat_t;

typedef struct {
	lws_dll2_t			list; /* managed by an owner via LSM_SCHEMA_DLL2 / lsm_task */
	lws_dll2_t			pending_assign_list;

	const struct sai_event		*one_event; /* event we are associated with */

	char				platform[96];
	char				build[4096]; /* strsubst and serialized */
	char				taskname[96];
	char				packages[2048];
	char				artifacts[256];
	char				prep[4096];  /* only build is serialized */
	char				cmake[4096];  /* only build is serialized */
	char				builder[65 + 5];
	char				event_uuid[65];
	char				art_up_nonce[33];
	char				art_down_nonce[33];
	char				uuid[65];
	char				builder_name[96];
	char				cpack[512];
	char				script[4096];
	char				branches[256];

	struct lwsac			*ac_task_container;

	const char			*server_name;		/* used in offer */
	const char			*repo_name;		/* used in offer */
	const char			*git_ref;		/* used in offer */
	const char			*git_hash;		/* used in offer */
	const char			*git_repo_url;		/* used in offer */
	uint64_t			last_updated;
	uint64_t			started;
	/*
	 * started, in UTC us, the datum for the run's log: the builder's
	 * first row for the run comes from then, so a row's UTC is this plus
	 * how long after the first row it is
	 */
	uint64_t			started_us;
	uint64_t			duration;
	int				state;
	int				uid;
	int				build_step;
	int				build_step_count;

	/* estimations for builder resource consumption */
	unsigned int			est_peak_mem_kib;
	unsigned int			est_disk_kib;
	unsigned int			est_wallclock_ms;
	unsigned int			est_compute_ms;
	unsigned int			task_log_limit;

	int				parallel;
	char				told_ongoing;

	char				rebuildable;
	int				run;
	/*
	 * Nonzero for an idle task: a "lane" that only runs in time builders
	 * would otherwise spend idle, one slice (run) at a time, and that
	 * does not count towards its event's state.  See README-idle.md.
	 */
	int				idle;
	/*
	 * Optional name of the repo's shared pool the task works with, eg,
	 * "fuzz" for fuzzing corpora.  The builder keeps it synced with the
	 * server while the task runs.  See READMEs/README-pool.md.
	 */
	char				pool[33];
	/*
	 * The configuration this task's runs "after", if any: it is gated
	 * until that configuration's task succeeds, then its builder fetches
	 * that task's artifacts before it starts.  after_uuid is that task,
	 * once it's known, see sais_task_gates_resolve().
	 */
	char				after_name[96];
	char				after_uuid[65];
	/*
	 * Nonzero for an idle task's run that the builder had to stop
	 * because it ran past the end of its slice, so admins can see the
	 * lane needs looking at.  Like a failed run, it's kept for longer.
	 */
	int				overran;
	/*
	 * Nonzero for a run sai-server gave up on because the builder doing
	 * it disconnected.  A task whose runs keep getting lost like that is
	 * failed rather than retried forever.
	 */
	int				lost;
	/*
	 * While a builder has the task's job dir, the unix time until which it
	 * may: set when a builder accepts each step, 0 once the task is over.
	 * A step that has not finished by then fails the task, and the
	 * builder is told to stop it and erase the job dir.
	 */
	uint64_t			occupied_until;
	/*
	 * The unix time the builder accepted the step that set occupied_until,
	 * so we can say when it was taken: the occupation's length follows the
	 * builder's own step limit, so it can't be worked back from the end.
	 */
	uint64_t			occupied_from;
} sai_task_t;

struct saib_logproxy {
	char				sockpath[128];
	struct sai_nspawn		*ns;
	int				log_channel_idx;
};

struct saib_resproxy {
	char				sockpath[128];
	struct sai_nspawn		*ns;
};

struct saib_pool;

struct sai_nspawn {
	char				inp[512];
	char				inp_vn[16];
	char				path[384];
	char				script_path[290];

	struct saib_logproxy		slp_control;
	struct saib_logproxy		slp[2];
	struct lws_vhost		*vhosts[3];

	lws_dll2_t			list;		/* sai_plat owner lists sai_nspawns */
	struct sai_builder		*builder;
	struct lws_fsmount		fsm;
	struct saib_opaque_spawn	*op;
	sai_task_t			*task;

	unsigned int			log_count;
	unsigned int			killed_for_spew:1;

	struct lws			*stdwsi[3];
	uint8_t				stdwsi_paused[3];

#if defined(LWS_WITH_SPAWN)
	lws_spawn_resource_us_t		res;
#endif

	lws_sorted_usec_list_t		sul_cleaner;
	lws_sorted_usec_list_t		sul_mirror;
	lws_sorted_usec_list_t		sul_task_cancel;

	/* builder: sai_artifact_t of uploads still in flight for this ns */
	lws_dll2_owner_t		artifact_owner;

	/* builder: the task's pool, if any, and waiting for it to sync */
	struct saib_pool		*pool;
	lws_dll2_t			pool_wait_list;

	/*
	 * builder: fetching the artifacts of the task this one runs after,
	 * before its first step, see b-inputs.c
	 */
	struct lws_ss_handle		*inputs_ss;
	lws_sorted_usec_list_t		sul_inputs;
	uint8_t				inputs_tries;

	sai_plat_t			*sp; /* the sai_plat */
	struct sai_plat_server		*spm; /* the sai plat / server with the ss / wsi */

	/*
	 * builder: what the running step's cgroup had counted when it was
	 * last sampled, and when that was, see b-sample.c
	 */
	sai_step_sample_t		sample_last;
	lws_usec_t			sample_us;

	uint64_t			us_wallclock;
	uint64_t			us_cpu_user;
	uint64_t			us_cpu_sys;
	uint64_t			worst_mem;
	uint64_t			worst_stg;
	/*
	 * The most other steps that ran on this builder at once while this
	 * step ran, and the most their SAI_PARALLELs added up to: see
	 * saib_cotenancy_update() and sai_build_metric_t
	 */
	int				cot_max;
	int				cot_par_max;

	const char			*server_name;	/* sai-server name who triggered this, eg, 'warmcat' */
	const char			*project_name;	/* name of the git project, eg, 'libwebsockets' */
	const char			*ref;		/* remote refname, eg 'server' */
	const char			*hash;		/* remote hash */
	const char			*git_repo_url;

	int				retcode;
	int				instance_ordinal;
	int				count_artifacts;

	/*
	 * What we actually added to builder.ram_reserved_kib /
	 * disk_reserved_kib for this nspawn, so the destroy can give back
	 * exactly that and no more.  The task's estimates are not usable for
	 * that: an nspawn that failed before the reservation was made never
	 * added anything, and giving back its estimate anyway underflows the
	 * builder-wide counters (which then reject every subsequent task and
	 * make the deletion path purge job dirs).
	 */
	unsigned int			res_ram_kib;
	unsigned int			res_disk_kib;

	uint8_t				spins;
	uint8_t				state;		/* NSSTATE_ */
	uint8_t				stdcount;
	uint8_t				term_budget;

	uint8_t				retcode_set:1;
	uint8_t				idle_yield:1; /* we stopped this idle slice */
	uint8_t				idle_overran:1; /* ...it ran past its end */
	uint8_t				state_changed:1;
	uint8_t				user_cancel:1;
	uint8_t				user_killed:1;
	uint8_t				cancel_resumes:1; /* sai_cancel_t resume */
	uint8_t				erase_on_destroy:1; /* sai_cancel_t erase */
	uint8_t				reap_cb_called:1;
	uint8_t				destroying:1;
	uint8_t				inputs_wait:1; /* step waits for inputs */
};

/*
 * Builder is indicating he can't take the task and server should free it up
 * and try another builder.
 *
 */

enum {
	SAI_TASK_REASON_ACCEPTED  = 0,
 	SAI_TASK_REASON_DUPE	  = 1,
	SAI_TASK_REASON_BUSY	  = 2,
	SAI_TASK_REASON_DESTROYED = 3,
	/*
	 * Builder won't take the offered idle task right now, eg, because it
	 * has real work, or recently had.  Unlike BUSY, this says nothing
	 * about whether it can take real tasks.
	 */
	SAI_TASK_REASON_IDLE_DECLINED = 4,
	/*
	 * Builder can't take the step while what it estimates it will need,
	 * eg, memory, isn't free.  Unlike BUSY, which is about the builder's
	 * own limits, this is about the size of the step as offered.
	 */
	SAI_TASK_REASON_RESOURCES = 5,
};

typedef struct sai_rejection {
	struct lws_dll2 list;

	char				host_platform[65];
	char				task_uuid[65];
	unsigned int			avail_mem_kib;
	unsigned int			avail_sto_kib;
	unsigned int			ecode;
	unsigned int			step; /* 1-based; 0 = not given */
	unsigned char			reason;
} sai_rejection_t;

/*
 * Master is broadcasting that builders should stop work on the given task,
 * because, eg, the task was reset
 */

typedef struct sai_cancel {
	struct lws_dll2			list;
	char				task_uuid[65];
	unsigned int			erase;
	unsigned int			killed;
	/*
	 * The task isn't over: it will go on from a later step in the same
	 * job dir (pause, rebuild last step), so the builder must keep it
	 */
	unsigned int			resume;
} sai_cancel_t;

/*
 * Browser -> sai-web -> sai-server
 *
 * Open an ad-hoc shell on a builder
 */

typedef struct sai_openshell {
	lws_dll2_t			list;
	char				builder_name[96];
	char				task_uuid[65];
} sai_openshell_t;

typedef struct sai_closeshell {
	lws_dll2_t			list;
	char				task_uuid[65];
} sai_closeshell_t;

typedef struct sai_ptydata {
	lws_dll2_t			list;
	char				builder_name[96];
	char				task_uuid[65];
	int				channel;
	char				*data;
	size_t				len;
	unsigned int			cols;
	unsigned int			rows;
} sai_ptydata_t;

/*
 * Browser is asking a builder to rebuild
 */

typedef struct sai_rebuild {
	lws_dll2_t			list;
	char				builder_name[96];
} sai_rebuild_t;

typedef struct sai_platreset {
	lws_dll2_t			list;
	char				event_uuid[65];
	char				platform[65];
} sai_browse_rx_platreset_t;

typedef struct sai_builderdelete {
	lws_dll2_t			list;
	char				builder_name[96];
} sai_browse_rx_builderdelete_t;

struct sai_event;

typedef struct sai_event {
	struct lws_dll2			list;
	char				repo_name[65];
	char				repo_fetchurl[96];
	/* optional http(s) url for browsing the repo in a web ui */
	char				repo_weburl[128];
	char				ref[65];
	char				hash[65];
	char				uuid[65];
	char				source_ip[32];
	void				*pdb; /* server only, sqlite3 */
	uint64_t			created;
	uint64_t			last_updated;
	sai_event_state_t		state;
	int				uid;
	int				sec;
	/*
	 * Nonzero for an ad-hoc event, one an admin made in the web UI rather
	 * than a hook notification: SAI_ADHOC_CLONE, or SAI_ADHOC_CASUAL.
	 * Ad-hoc events are excluded from the notification dedupe on hash,
	 * from the project head status badge and from anything else that
	 * treats "newest event" as "state of the branch".
	 */
	int				adhoc;
	/* how many idle tasks ("lanes") the event has, see sai_task_t .idle */
	int				idle;
	/*
	 * Nonzero when sai-server deleted the event's own db to keep the event
	 * dbs under "event-db-limit-mb": only this row in the events table is
	 * left of it, its tasks, logs and artifacts are gone
	 */
	int				pruned;
	/*
	 * Nonzero when the event's content came from someone we don't trust:
	 * its notification was signed with one of sai-server's
	 * "notification-keys-untrusted", or an ad-hoc event was made from such
	 * a push or event.  Set when the event is made and never changed.  Its
	 * tasks only go to builders in sai-virt VMs, each VM held to the one
	 * event, never to a builder that outlives the event; and it doesn't
	 * speak for the state of its branch.  See "Trusted and untrusted
	 * notifications" in README.md.
	 */
	int				untrusted;

	lws_dll2_owner_t		watcher_owner; /* sai_watcher_t */
} sai_event_t;

/*
 * One event as sai-web's public feed of recent events reports it, and the
 * feed itself, so the JSON form of the feed (rss.json) is written by sai-web
 * and read by sai-push with the same lws_struct map
 */

typedef struct sai_feed_item {
	struct lws_dll2			list;
	char				uuid[65];
	char				project[65];
	/* the ref less any refs/heads/ */
	char				branch[65];
	char				ref[65];
	char				hash[65];
	char				fetchurl[96];
	char				weburl[128];
	/* eg, "building", "succeeded", see w-rss.c */
	char				state_name[16];
	char				summary[96];
	/* unix time the notification creating the event arrived */
	uint64_t			received;
	int				state;
	int				adhoc;
	/* sai_event_t .untrusted: sai-push never promotes it */
	int				untrusted;
	unsigned int			tasks_total;
	unsigned int			tasks_ok;
	unsigned int			tasks_bad;
	unsigned int			tasks_building;
	unsigned int			tasks_wait;
} sai_feed_item_t;

typedef struct sai_feed {
	/*
	 * Changes whenever an event joins or leaves the feed, or an event's
	 * state_name changes (but not when only task counts change)
	 */
	char				index[33];
	lws_dll2_owner_t		items; /* sai_feed_item_t */
} sai_feed_t;

typedef struct {
	struct lws_dll2			list;
	char				task_uuid[65];
	char				*log;
	uint64_t			timestamp;
	size_t				len;
	int				finished;
	int				channel;
	int				uid;

	/* builder can report this along with step completion */
	unsigned int			avail_mem_kib;
	unsigned int			avail_sto_kib;
	int				run;
	/*
	 * Nonzero if the builder said which run the log is for.  Logs from
	 * builders that don't say, and the server's own, are for the task's
	 * latest run at the time they arrive.
	 */
	unsigned int			run_given;
} sai_log_t;

typedef struct {
	struct lws_dll2			list;

	struct lws_ss_handle 		*ss;
	void				*opaque_data;

	struct sai_nspawn		*ns;
	/* builder: why the upload stopped, for the task log, if it did */
	const char			*why;
	char				task_uuid[65];
	char				artifact_up_nonce[33];
	char				artifact_down_nonce[33];
	char				blob_filename[65];
	char				path[256]; /* for unlink on completion */
	void				*blob;
	uint64_t			ofs;
	uint64_t			timestamp;
	size_t				len;
	int				uid;
	int				fd;
	char				sent_auth;
	char				sent_json;
	int				run;
} sai_artifact_t;

/* communication part of resource allocation requests */

typedef struct {
	const char			*resname;
	const char			*cookie;
	unsigned int			amount;
	unsigned int			lease;
} sai_resource_t;

typedef struct {
	lws_dll2_t			list_resource_wellknown;
	lws_dll2_t			list_resource_queued_leased;
	lws_dll2_t			list_pss;

	lws_sorted_usec_list_t		sul_expiry;

	const char			*cookie;

	time_t				requested_since_time;
	time_t				allocated_since_time;
	unsigned int			amount;
	unsigned int			lease_secs;

	/* cookie is overallocated */
} sai_resource_requisition_t;

typedef struct {
	lws_dll2_t			list;

	struct lws_context		*cx;

	/* any related resources listed here so we can get this object */
	lws_dll2_owner_t		owner; /* sai_resource_requisition_t */
	/* queue for pending requests on this resource */
	lws_dll2_owner_t		owner_queued; /* sai_resource_requisition_t */
	/* list of allocated leases */
	lws_dll2_owner_t		owner_leased; /* sai_resource_requisition_t */

	const char			*name;
	long				budget;
	long				allocated;

	/* name is overallocated */
} sai_resource_wellknown_t;

typedef struct {
	lws_dll2_t			list;
	const char			*msg;
	size_t				len;
	/* msg is overallocated */
} sai_resource_msg_t;

struct sai_plat;

/*
 * One SS per unique server the builder connects to; one of these as the SS
 * userdata object
 *
 * May be in use by multiple plats offered by same builder to same server
 */

typedef struct sai_plat_server {
	lws_dll2_t			list;

	lws_dll2_owner_t		resource_pss_list; /* so we can find the cookie */

	struct lws_buflist2_owner	bl_to_srv;

	char				resproxy_path[128];

	/* for load reporting */
	lws_sorted_usec_list_t		sul_load_report;
	unsigned int			viewer_count;
	/* the server said it understands sai_sample_t, see b-sample.c */
	char				samples_wanted;

	const char			*url;
	const char			*name;

	struct lws_ss_handle 		*ss;
	void				*opaque_data;

	lws_dll2_t			*last_logging_nspawn;
	struct sai_plat			*last_logging_platform;

	int				refcount;

	int				index;  /* used to create unique build dir path */

	uint16_t			retries;
	unsigned int			tx_flags;

	char				last_msg_start[128];
	uint8_t				inside_msg;
	uint8_t				tx_corrupted;

	/*
	 * About the current connection to the server, for the [DISCON] log
	 * line when it ends: why we dropped it, if we did, see
	 * saib_spm_drop_why(), and how it was going until then
	 */
	char				drop_why[256];
	lws_usec_t			us_connected;
	lws_usec_t			us_last_rx;
	lws_usec_t			us_last_tx;
	uint64_t			rx_bytes;
	uint64_t			tx_bytes;
	uint32_t			rx_msgs;
	uint32_t			tx_msgs;
	uint32_t			illegal_som; /* tx'd SOM inside a msg */

	struct lejp_ctx			ctx;
	lws_struct_args_t		a;
} sai_plat_server_t;

struct sai_env {
	lws_dll2_t			list;

	const char			*name;
	const char			*value;
};

typedef struct sai_plat_server_ref {
	lws_dll2_t			list;
	sai_plat_server_t		*spm;
	char				was_active;
} sai_plat_server_ref_t;

/* common struct for lists of task uuids on a builder */
typedef struct sai_uuid_list {
	lws_dll2_t			list;
	lws_usec_t			us_time_listed;
	char				uuid[65];
	char				started;
	char				idle; /* server: it's an idle task */
	/*
	 * server: the step in flight's demand on its machine, 0 between
	 * steps, when it was offered, and the machine's load integral then,
	 * see s-hardware.c
	 */
	int				demand;
	int				step;		/* 1-based, that the demand is for */
	lws_usec_t			step_started;
	/* server: when the step's demand came off, its row in, 0 if it's on */
	lws_usec_t			step_ended;
	lws_usec_t			plan_wall;	/* how long the plan gave it, 0 unknown */
	int				own;		/* the cores it can use, x1000 */
	uint64_t			work;		/* its work, us of a core, 0 unknown */
	uint64_t			work_done;	/* what it has had of that, x1000 */
	uint64_t			load_at_start;
	/*
	 * server: why the planner picked the task, for its log once the
	 * builder takes it, see sais_allocate_task()
	 */
	char				why[160];
} sai_uuid_list_t;

/*
 * One of these instantiated per platform instance
 *
 * It lists a sai_plat_server per server / ss that can use the platform
 *
 * It contains an nspawn for each platform builder instance
 *
 * It's also used as the object on server side that represents a builder /
 * platform instance and status.
 *
 *
 * Caution: about the naming, there are `builder platform triplets`, which bind
 * to the .sai.json description of the type of builder needed for particular
 * tasks.  These look like, eg:
 *
 * rocky9/x86_64-amd/gcc
 * coverity/x86_64/gcc
 *
 * and then there are `builder device names` which represent individual physical
 * builder devices which can be powered up and down.  These look like, eg
 *
 * l2
 * ubuntu_rpi4
 *
 * One builder can offer multiple different platform triplets.  In the examples
 * above, the builder l2 offers both rocky9/x86_64-amd/gcc and
 * coverity/x86_64/gcc on the same box.
 *
 * When sai-server looks for a matching builder platform triplet needed by a
 * task, it's not bothered which device it binds the job to, if more than one
 * offer the platform.  So you can have multiple builder devices offering
 * popular platforms and jobs should be shared between them.  At other times
 * sai has to disambiguate the device + platform triplet, in these cases it
 * looks like:
 *
 * l2.rocky9/x86_64-amd/gcc
 * l2.coverity/x86_64/gcc
 *
 * For power purposes, only the builder device name is considered, since we can
 * only turn the whole device on or off.  If any platform offered by the builder
 * is in use, the builder device is kept on.
 */

typedef struct sai_plat {
	lws_dll2_t			sai_plat_list;

	lws_dll2_owner_t		servers; /* list of sai_plat_server_ref_t */

	lws_sorted_usec_list_t		sul_find_jobs; /* server */

	char				peer_ip[48];

	const char			*name;
	const char			*platform;
	const char			*pcon; /* PCON name */

	struct lejp_ctx			ctx;
	lws_dll2_owner_t		nspawn_owner;
	struct lwsac			*deserialization_ac;

	struct lws_context		*cx;
	struct lws			*wsi; /* server side only */
	void				*vhd;

	lws_dll2_owner_t		env_head;
	char				sai_hash[41];
	char				lws_hash[41];
	uint64_t			uid;
	lws_dll2_owner_t		loads;
	int				online; /* 1 = connected, 0 = offline */
	uint64_t			last_seen; /* unix time */
	int				powering_up; /* 1 = sai-power is booting it */
	int				powering_down;
	/* server: the token of the VM it's in, "" if none, see s-vm.c */
	char				vm_token[SAI_VM_TOKEN_LEN + 1];
	unsigned int			job_limit;
	unsigned int			step_timeout_secs; /* the most a step may run */

	/*
	 * Idle tasks: from the builder conf "idle" object on the platform,
	 * and told to the server with the platform.  A zero share means the
	 * platform takes no idle tasks.
	 */
	unsigned int			idle_share; /* % of idle time to fill */
	unsigned int			idle_instances; /* concurrent idle tasks */
	unsigned int			idle_slice_secs; /* length of one slice */
	unsigned int			idle_settle_secs; /* builder only */

	/* server side only: builder resource tracking */
	lws_dll2_owner_t		inflight_owner; /* sai_uuid_list_t */
	int				avail_slots;
	unsigned int			avail_mem_kib;
	unsigned int			avail_sto_kib;
	/* server: don't offer idle tasks before this, after a decline */
	lws_usec_t			idle_backoff_until;

	unsigned int			windows;
	unsigned int			power_managed;
	unsigned int			stay_on;
	char				busy;

	/*
	 * The physical machine this platform's steps consume cpu, memory and
	 * disk from.  Platforms of one sai-builder process share it, since
	 * they are the one machine; the builder conf names it when two
	 * sai-builder processes share one, eg, a container and its host.
	 * It's the builder's host name unless the conf says otherwise.
	 */
	char				hardware[96];
	/*
	 * server side only: the group of platforms on that hardware, see
	 * s-hardware.c
	 */
	struct sais_hardware		*hw;
	/* what the planner is doing with its machine, see s-hardware.c */
	int				plan_state;
	char				plan_info[128];
	/*
	 * server side only: the most tasks seen running on it at once, which
	 * is what the planner takes its capacity to be when the builder is
	 * too old to say its job_limit, see s-plan.c
	 */
	unsigned int			plan_hwm;

	int				index; /* used to create unique build dir path */
} sai_plat_t;

/*
 * The planner's plan: what each platform will run next and why, and when
 * each open event should finish.  Made by sai-server (s-plan.c), passed to
 * sai-web and on to browsers as "com.warmcat.sai.plan", see "What runs
 * next" in README-planner.md.  Times are unix seconds, 0 when unknown.
 */

typedef struct sai_plan_entry {
	lws_dll2_t			list;
	char				uuid[65];	/* task */
	char				taskname[96];
	char				event_uuid[33];
	char				repo_name[65];
	char				reason[160];	/* why it's here */
	uint64_t			start;
	uint64_t			end;
	unsigned int			est_ms;		/* what it should take */
	int				quality;	/* % of its steps with rows */
	int				running;	/* already going */
} sai_plan_entry_t;

typedef struct sai_plan_platform {
	lws_dll2_t			list;
	char				platform[96];
	char				machine[128];	/* its machine's load and limit */
	lws_dll2_owner_t		next;		/* sai_plan_entry_t, in order */
	uint64_t			drain;		/* when its queue is done */
	int				concurrency;	/* tasks it runs at once */
	int				online;		/* builders for it */
	int				running;
	int				queued;		/* all of them, not just .next */
} sai_plan_platform_t;

typedef struct sai_plan_event {
	lws_dll2_t			list;
	char				uuid[33];
	char				bottleneck[96];	/* the platform it waits on */
	char				why[128];
	uint64_t			eta;
	int				left;		/* tasks not finished */
	int				running;
	int				unknown;	/* tasks with no history */
} sai_plan_event_t;

typedef struct sai_plan {
	lws_dll2_owner_t		platforms;	/* sai_plan_platform_t */
	lws_dll2_owner_t		events;		/* sai_plan_event_t */
	uint64_t			generated;
	char				strategy[400];	/* the policy, in words */
} sai_plan_t;

typedef struct sai_plat_owner {
	lws_dll2_owner_t		plat_owner;

} sai_plat_owner_t;

typedef struct sai_repo {
	char				*name;
	char				*fetch_url;
	char				*notification_key;
} sai_repo_t;

typedef enum {
	SAILOGA_STARTED,
} sai_log_action_t;

typedef struct sai_browse_rx_evinfo {
	char				event_hash[65];
	int				state;
} sai_browse_rx_evinfo_t;

typedef struct sai_browse_rx_taskinfo {
	char				task_hash[65];
	uint64_t			last_log_ts;
	/*
	 * The highest logs.uid the browser already has for this task + run, so
	 * a reconnecting or refreshing browser resumes where it left off.
	 *
	 * This used to be done with last_log_ts, but the log timestamps come
	 * from the builder's lws_now_usecs(), ie, its CLOCK_MONOTONIC, which is
	 * relative to that machine's boot: a builder VM that reboots (or any
	 * other builder taking over) issues timestamps below the cursor and
	 * every row after that is silently never delivered.  uid is the logs
	 * table's autoincrement primary key, so it only ever increases.
	 */
	uint64_t			last_log_uid;
	unsigned int			log_start;
	unsigned int			js_api_version;
	unsigned int			offset;
	uint8_t				logs;
	int				run;
	/*
	 * When sent with an empty task_hash (overview request), the browser
	 * also passes the project + ref it currently has selected, so the
	 * server can return the overview scoped to that project + branch.
	 */
	char				project[65];
	char				ref[65];
} sai_browse_rx_taskinfo_t;

/*
 * Browser -> sai-web requests for the unique project list and the unique
 * branch list for a given project.  Both are read-only and need no auth.
 */
typedef struct sai_browse_rx_branchlist {
	char				project[65];
} sai_browse_rx_branchlist_t;

/*
 * What kind of ad-hoc event it is, sai_event_t .adhoc
 */
enum {
	SAI_ADHOC_NONE,
	/*
	 * A single-task event seeded from an existing task, with its build
	 * script perhaps edited, see sai_browse_rx_taskclone_t
	 */
	SAI_ADHOC_CLONE,
	/*
	 * The casual tasks asked for on a scratch push's tree, all in one
	 * event per push, see sai_casualtask_t
	 */
	SAI_ADHOC_CASUAL,
};

/*
 * Browser -> sai-web -> sai-server: admin asks for a new ad-hoc event with a
 * single task, seeded from an existing task (build dimension, platform, repo
 * and so on are inherited from the seed), but building the head of "ref" as
 * last pushed to the server, and with a possibly-edited build script.
 *
 * The browser never supplies the repo or its fetch url; those are taken from
 * the seed task's event on the server side.  The ref is resolved to a hash on
 * the server from the pushes table, so the browser cannot name an arbitrary
 * hash either.
 */
typedef struct sai_browse_rx_taskclone {
	char				seed_uuid[65];
	char				ref[65];
	char				build[4096];
} sai_browse_rx_taskclone_t;

/*
 * Browser -> sai-web -> sai-server: admin asks for a casual task, the seed
 * task's configuration on its platform, elaborated from the .sai.json of the
 * last push to the scratch ("_") branch "ref" of the seed's project.  "hash"
 * is the head of ref the browser was told about, if it was pushed again since,
 * the request is refused rather than build something else.
 *
 * The casual tasks for one scratch push all go in one SAI_ADHOC_CASUAL event.
 * If it already has this one, it's given a new try instead, or with "fresh",
 * all its tries are removed and it starts again.
 *
 * "req" is the browser's nonce for the request, the sai_casualresult_t comes
 * back with it.  See README-adhoc-builds.md.
 */
typedef struct sai_casualtask {
	char				seed_uuid[65];
	char				ref[65];
	char				hash[65];
	char				req[17];
	int				fresh;
} sai_casualtask_t;

/*
 * sai-server -> sai-web -> the browser that sent the sai_casualtask_t: how it
 * went, as something to show the user
 */
typedef struct sai_casualresult {
	char				req[17];
	char				event_uuid[33];
	char				task_uuid[65];
	char				msg[192];
	int				ok;
} sai_casualresult_t;

/* sai-power -> sai-server, tells it that a platform is being powered up */
typedef struct sai_power_state {
	lws_dll2_t			list; /* for parser */
	char				host[256];
	int				powering_up;
	int				powering_down;
} sai_power_state_t;

/*
 * What one step of a task took on one builder platform.
 *
 * key is the hash of the builder platform name, the task name and the
 * project, so every step of every run of that task on that platform is under
 * the one key, whatever ref it built.  The ref is kept as a column to prefer
 * rows from the same ref when there are any.
 *
 * step_hash identifies the step by what it ran, not where it came in the
 * build, so editing the build doesn't mix up the history of the steps that
 * didn't change, see sai_step_hash().
 *
 * cotenants is the most other steps that were running on the builder at any
 * time while this one ran, over all the platforms of that sai-builder process,
 * and cotenant_parallel the most their SAI_PARALLELs added up to.  Both zero
 * means the step had the builder to itself, so its times mean what they say.
 */
typedef struct sai_build_metric {
	lws_dll2_t			list;
	char				key[65];
	char				task_uuid[65];
	char				builder_name[96];
	char				project_name[96];
	char				ref[96];
	char				hardware[96]; /* sai_plat_t.hardware */
	char				taskname[96];
	char				step_hash[65];
	uint64_t			unixtime;/* actually autoincrement index in sql3 */
	uint64_t			unix_time;
	uint64_t			us_cpu_user;
	uint64_t			us_cpu_sys;
	uint64_t			wallclock_us;
	uint64_t			peak_mem_rss;
	uint64_t			stg_bytes;
	int				parallel;
	int				step;
	int				cotenants;
	int				cotenant_parallel;
	/*
	 * Added by sai-server as the row lands, see s-planner.c: what the
	 * step counted as on its machine, the mean demand the machine
	 * carried while it ran (x100), and how much of a core each unit of
	 * its demand delivered (x1000), 0 when it isn't a measure of the
	 * machine, eg, a git step or an idle task
	 */
	int				demand;
	int				load_x100;
	int				eff_x1000;
	/* server only, not stored: the least cpu the step was done in here */
	uint64_t			ref_cpu;
} sai_build_metric_t;

/*
 * Browser -> sai-web -> sai-server -> sai-power
 *
 * A browser user wants to set or release a "stay" on a builder, so it won't
 * power down automatically when idle.
 */
typedef struct sai_stay {
	lws_dll2_t			list;
	char				builder_name[64];
	char				pcon_name[64];
	unsigned int			stay_on; /* 0 = release, 1 = set */
} sai_stay_t;

typedef struct sai_controlled_builder {
	lws_dll2_t			list;
	char				name[64];
} sai_controlled_builder_t;

/* sai-power -> sai-server, tells it about power controllers */
typedef struct sai_power_controller {
	lws_dll2_t			list;
	lws_dll2_owner_t 		controlled_builders_owner;
	char				name[64];
	char				type[32];
	char				depends_on[64];
	char				power_on_type[16];
	char				power_on_url[128];
	char				power_on_mac[24];
	char				power_off_type[16];
	char				power_off_url[128];
	char				power_monitor_url[128];
	unsigned int			on;
	unsigned int			manual_on;
} sai_power_controller_t;

/* sai-power -> sai-server, tells it the builders it can manage */
typedef struct sai_power_managed_builder {
	lws_dll2_t			list;
	char				name[64];
	unsigned int			stay_on;
} sai_power_managed_builder_t;

typedef struct sai_power_managed_builders {
	lws_dll2_t			list;
	lws_dll2_owner_t 		builders; /* sai_power_managed_builder_t */
	lws_dll2_owner_t 		power_controllers; /* sai_power_controller_t */
} sai_power_managed_builders_t;


typedef struct sai_stay_state_update {
	lws_dll2_t			list;
	char				builder_name[64];
	unsigned int			stay_on;
} sai_stay_state_update_t;

/* Builder -> sai-power registration */

typedef struct sai_builder_platform {
	lws_dll2_t			list;
	char				name[64];
} sai_builder_platform_t;

typedef struct sai_builder_registration {
	lws_dll2_t			list;
	lws_dll2_owner_t		platforms_owner; /* sai_builder_platform_t */
	char				builder_name[64];
	char				power_controller_name[64];
	char				power_on_type[16];
	char				power_on_url[128];
	char				power_on_mac[24];
	char				power_off_type[16];
	char				power_off_url[128];
	char				power_monitor_url[128];
	char				secret[129]; /* fleet link-key (wire only) */
} sai_builder_registration_t;

typedef struct tasmota_data {
	unsigned int		voltage_v;
	unsigned int		current_ma;
	unsigned int		active_power_w;
	unsigned int		apparent_power_va;
	unsigned int		reactive_power_var;
	unsigned int		power_factor_scaled_1000;
	unsigned int		energy_today_wh;
	unsigned int		energy_yesterday_wh;
	unsigned int		energy_total_wh;
} tasmota_data_t;

typedef struct sai_pcon_energy_report_item {
	lws_dll2_t		list;
	tasmota_data_t		data;
	char			name[64];
} sai_pcon_energy_report_item_t;

typedef struct sai_pcon_energy_report {
	lws_dll2_owner_t	items;
} sai_pcon_energy_report_t;

typedef struct sai_pcon_control {
	lws_dll2_t		list;
	char			pcon_name[64];
	char			on;
} sai_pcon_control_t;

/*
 * A builder that has real (not idle) work bound to it, so it won't be taking
 * any of the platform's unmet tasks
 */
typedef struct sai_busy_builder {
	lws_dll2_t		list;
	char			name[96]; /* host.platform */
} sai_busy_builder_t;

/* how many of a platform's unmet tasks are one event's */
typedef struct sai_pending_event {
	lws_dll2_t		list;
	char			event[33];
	unsigned int		unmet;
} sai_pending_event_t;

typedef struct sai_platform_pending_task {
	lws_dll2_t		list;
	char			plat[64];
	unsigned int		pending;
	unsigned int		unmet;
	lws_dll2_owner_t	busy; /* sai_busy_builder_t */
	lws_dll2_owner_t	events; /* sai_pending_event_t */
} sai_platform_pending_task_t;

/*
 * A VM sai-virt spawned, see "One event to a VM" in README-sai-virt.md.
 *
 * sai-virt tells sai-server the VMs it has, com.warmcat.sai.virt.vms: each
 * one's name, an id that says which instance of that name it is, since names
 * are used again, the token only that instance was given, once its builder
 * has asked for it, and the event sai-server last said it's for, so a
 * sai-server that restarted learns it again.  The builder in the VM proves
 * who it is to sai-server with the token, in place of the fleet's link-key.
 *
 * sai-server tells sai-virt, in com.warmcat.sai.power.pending_tasks, which
 * event each VM is for, by name and id: the event of the first task it gave
 * it, and the only one it will give it tasks from.  No token goes that way.
 */
typedef struct sai_virt_vm {
	lws_dll2_t		list;
	char			name[64];
	char			id[17]; /* which instance of the name, not secret */
	char			token[SAI_VM_TOKEN_LEN + 1]; /* "" until its builder asked for it */
	char			event[33]; /* "" until it's given a task */
	char			host[64]; /* server: the sai-virt it's on */
} sai_virt_vm_t;

typedef struct sai_virt_vms {
	char			host[64]; /* the sai-virt these are all of */
	lws_dll2_owner_t	vms; /* sai_virt_vm_t */
} sai_virt_vms_t;

#define SAI_VIRT_VMS_SCHEMA "com.warmcat.sai.virt.vms"

typedef struct sai_platform_pending_tasks {
	lws_dll2_t		list;
	char			pcons[1024];
	lws_dll2_owner_t	tasks; /* sai_platform_pending_task_t */
	lws_dll2_owner_t	vms; /* sai_virt_vm_t, name and event only */
} sai_platform_pending_tasks_t;

/*
 * Because the definitions of these arrays of map structs are mostly in
 * common/struct-metadata.c, we are forced to repeat the length of the struct
 * so we can know the length at the usage.
 *
 * We must take care to also maintain these lengths when the struct definitions
 * change length.
 */

extern const lws_struct_map_t
	lsm_stay[3],
	lsm_schema_stay[1],
	lsm_power_managed_builder[2],
	lsm_power_managed_builders_list[2],
	lsm_schema_power_managed_builders[1],
	lsm_power_controller[12],
	lsm_schema_json_map_task[],
	lsm_schema_sq3_map_task[],
	lsm_schema_sq3_map_event[],
	lsm_schema_json_map_log[],
	lsm_schema_sq3_map_log[],
	lsm_schema_sq3_map_plat[1],
	lsm_schema_json_map_artifact[1],
	lsm_schema_sq3_map_artifact[1],
	lsm_schema_map_ta[1],
	lsm_schema_map_plat_simple[1],
	lsm_event[17],
	lsm_task[41],
	lsm_log[9],
	lsm_artifact[9],
	lsm_plat_list[1],
	lsm_plan_entry[10],
	lsm_plan_platform[8],
	lsm_plan_event[7],
	lsm_plan[3],
	lsm_schema_map_plan[1],
	lsm_schema_map_plat[1],
	lsm_task_rej[5],
	lsm_task_cancel[4],
	lsm_schema_json_map_can[1],
	lsm_schema_json_map_task[1],
	lsm_schema_json_map_event[1],
	lsm_feed_item[18],
	lsm_feed[2],
	lsm_schema_json_map_feed[1],
	lsm_resource[4],
	lsm_power_state[3],
	lsm_openshell[2],
	lsm_schema_openshell[1],
	lsm_closeshell[1],
	lsm_schema_map_active_shells[1],
	lsm_schema_active_shells[1],
	lsm_schema_closeshell[1],
	lsm_ptydata[7],
	lsm_schema_ptydata[1],
	lsm_rebuild[1],
	lsm_schema_rebuild[1],
	lsm_schema_map_build_metric[1],
	lsm_schema_sq3_map_build_metric[1],
	lsm_load_report_members[9],
	lsm_sample[16],
	lsm_schema_json_sample[1],
	lsm_schema_sq3_map_sample[1],
	lsm_schema_sq3_map_step_sample[1],
	lsm_schema_json_task_rej[1],
	lsm_stay_state_update[2],
	lsm_schema_stay_state_update[1],
	lsm_build_metric[22],
	lsm_plat[22], /* +1 for pcon, +1 for hardware, +2 planner, +1 job_limit, +1 step_timeout_secs */
	lsm_builder_platform[1],
	lsm_builder_registration[10],
	lsm_schema_sq3_map_power_controller[1],
	lsm_schema_sq3_map_controlled_builder[1],
	lsm_schema_builder_registration[1],
	lsm_schema_sq3_map_builder_registration[1],
	lsm_pcon_energy_report[1],
	lsm_schema_pcon_energy[1],
	lsm_pcon_control[2],
	lsm_schema_pcon_control[1],
	lsm_taskclone[3],
	lsm_schema_taskclone[1],
	lsm_casualtask[5],
	lsm_schema_casualtask[1],
	lsm_casualresult[5],
	lsm_schema_casualresult[1],
	lsm_watcher_rule[6],
	lsm_watcher_ui_rule[4],
	lsm_watcher_service[7],
	lsm_watcher[8],
	lsm_schema_sq3_map_watcher[1],
	lsm_schema_json_map_watcher[1],
	lsm_watcher_conf[1],
	lsm_busy_builder[1],
	lsm_pending_task[5],
	lsm_virt_vm[4],
	lsm_virt_vms[2],
	lsm_schema_virt_vms[1],
	lsm_pending_tasks[3],
	lsm_schema_pending_tasks[1];

extern const lws_ss_info_t ssi_said_logproxy;
extern struct lws_ss_handle *ssh[3];

typedef void (*saicom_drain_cb)(void *opaque);

int
saicom_lp_add(struct lws_ss_handle *h, const char *buf, size_t len);

struct lws_ss_handle *
saicom_lp_ss_from_env(struct lws_context *context, const char *env_name);

int
saicom_lp_callback_on_drain(saicom_drain_cb cb, void *opaque);

int
sai_uuid16_create(struct lws_context *context, char *dest33);

const char *
sai_task_describe(sai_task_t *task, char *buf, size_t len);

/*
 * The build_metrics key: all the steps of all the runs of a task on a builder
 * platform, whatever ref they built, see sai_build_metric_t
 */
int
sai_metrics_hash(uint8_t *key, size_t key_len, const char *sp_name,
		 const char *taskname, const char *project_name);

/*
 * The identity of a build step for build_metrics: a fixed name for the git
 * mirror and checkout steps (0 and 1), else the hash of the step's own line
 * of the build, which is the task's script when that step is offered.  Both
 * ends compute it from what they have, nothing crosses the wire.
 */
int
sai_step_hash(char *hex, size_t hex_len, int build_step, const char *script);

const char *
sai_get_ref(const char *fullref);

/*
 * Input validation helpers for attacker-influenced strings that arrive via
 * signed git-hook notifications and are later interpolated into shell scripts
 * and filesystem paths on the builder.  See src/common/c-utils.c.
 */
int
sai_str_has_shell_metachars(const char *s);

int
sai_is_git_hash(const char *s);

int
sai_is_safe_ref(const char *s);

/*
 * The .sai.json "artifacts" field is repo-controlled and reaches the
 * builder as a comma-separated list of globs, possibly with a path part
 * before the first '*', eg "build/ *.rpm,*.tar.gz".  The builder scans
 * them under the per-instance build dir and renames what it matches into
 * its uploads dir, so a pattern whose path part climbs out of the
 * instance dir (a ".." component, an absolute pattern, or a windows
 * drive / UNC shape) turns repo content into host-file exfiltration and
 * destructive moves.  These return 1 when safe to scan, else 0.
 */
int
sai_artifacts_pattern_safe(const char *pat);

int
sai_artifacts_list_safe(const char *list);

void
sai_dump_stderr(const uint8_t *buf, size_t w);

/*
 * Log what the system we're on looks like, a line per item: the lws build,
 * hostname, OS, RAM, time, every address on every interface, the resolver.
 * Called once the fleet log link is up, so the lines are in the fleet logs
 * and say where a daemon's logs came from.
 */
void
saicom_sysinfo_log(struct lws_context *cx);

int
sai_ss_queue_frag_on_buflist_REQUIRES_LWS_PRE(struct lws_ss_handle *h,
					      struct lws_buflist **buflist,
					      void *buf, size_t len,
					      unsigned int ss_flags);

int
sai_ss_serialize_queue_helper(struct lws_ss_handle *h,
			      struct lws_buflist **buflist,
			      const lws_struct_map_t *map,
			      size_t map_len, void *root);

/*
 * A JSON message composed in a heap buffer grown to fit it, for the messages
 * nothing bounds, eg, ones listing the fleet or carrying a build script.
 * There are LWS_PRE bytes before the JSON, so it can go straight to
 * lws_write(), and a NUL after it.  Zero one to start, and
 * sai_json_buf_free() it when done with it, however the composing went.
 */
typedef struct sai_json_buf {
	uint8_t			*json;	/* LWS_PRE into the allocation */
	size_t			len;	/* of the JSON, not counting the NUL */
	size_t			room;	/* allocated for the JSON and NUL */
} sai_json_buf_t;

/* append the JSON for an lws_struct object, returns 0 if it went OK */
int
sai_json_buf_serialize(sai_json_buf_t *jb, const lws_struct_map_t *map,
		       size_t map_len, void *root);

/* append bytes, eg, the fixed parts of a composed message, 0 if OK */
int
sai_json_buf_append(sai_json_buf_t *jb, const void *p, size_t len);

void
sai_json_buf_free(sai_json_buf_t *jb);

lws_ss_state_return_t
sai_ss_tx_from_buflist_helper(struct lws_ss_handle *ss, struct lws_buflist **buflist,
			      uint8_t *buf, size_t *len, int *flags);

lws_ss_state_return_t
sai_ss_tx_from_buflist2_helper(struct lws_ss_handle *ss,
			       struct lws_buflist2_owner *bl, uint8_t *buf,
			       size_t *len, int *flags);

int
sai_event_db_ensure_open(struct lws_context *cx, lws_dll2_owner_t *sqlite3_cache,
			 const char *sqlite3_path_lhs, const char *event_uuid,
			  char create_if_needed, struct sqlite3 **ppdb);
void
sai_event_db_close(lws_dll2_owner_t *sqlite3_cache, struct sqlite3 **ppdb);

int
sai_event_db_close_all_now(lws_dll2_owner_t *sqlite3_cache);

void
sai_event_db_path(char *buf, size_t len, const char *sqlite3_path_lhs,
		  const char *event_uuid, const char *suffix);

int
sai_event_db_cache_drop(lws_dll2_owner_t *sqlite3_cache, const char *event_uuid);

uint64_t
sai_event_db_disk(const char *sqlite3_path_lhs, const char *event_uuid,
		  time_t *mtime, int *files);

int
sai_event_db_delete_database(const char *sqlite3_path_lhs, const char *event_uuid);

int
sai_sqlite3_statement(struct sqlite3 *pdb, const char *cmd, const char *desc);

/* not everyone including us includes sqlite3.h */
struct sqlite3_stmt;

int
sai_sqlite3_step_done(struct sqlite3 *pdb, struct sqlite3_stmt *sm,
		      const char *desc);

/*
 * Pools: a repo's named sets of files that the builders running its tasks keep
 * synced through sai-server, eg, fuzzing corpora.  See READMEs/README-pool.md.
 *
 * A builder opens a connection to sai-server's /builder endpoint for each
 * sync, proves the link key as usual, then sends a JSON "hello" naming the
 * task it syncs for, with the task's artifact upload nonce, which decides the
 * repo and pool.  After that, both ways, it's a stream of binary records:
 *
 *   u8 type, u8 ns, u16 name length, u32 data length (big endian),
 *   the name, then the data
 *
 * Names are "<sub>/<name>", eg, "corpus-h2/<sha1>", except as noted.
 */

#define SAI_POOL_SCHEMA		"com.warmcat.sai.pool"
#define SAI_POOL_REC_HDR_LEN	8
#define SAI_POOL_REC_NAME_MAX	128
/* the most one corpus or known entry may be */
#define SAI_POOL_ENTRY_MAX	(1024u * 1024u)
/* the most one finding may be */
#define SAI_POOL_FINDING_MAX	(8u * 1024u * 1024u)
/*
 * The most an OFFER (and so the WANT answering it) may list, the sender splits
 * longer lists over several; and the most a REPLACE's list of names to keep,
 * which can't be split, may be
 */
#define SAI_POOL_OFFER_MAX	(512u * 1024u)
#define SAI_POOL_LIST_MAX	(8u * 1024u * 1024u)

enum {
	/*
	 * Both ways, and the entries are content addressed: the name is the
	 * lowercase hex sha1 of the content
	 */
	SAI_POOL_NS_CORPUS,
	/* server -> builder only, content addressed, eg, known reproducers */
	SAI_POOL_NS_KNOWN,
	/* builder -> server only, any safe name, eg, fuzzer findings */
	SAI_POOL_NS_FINDINGS,

	SAI_POOL_NS_COUNT
};

enum {
	/* builder -> server */

	SAI_POOL_REC_PULL	= 1,	/* data: u64 BE cursor we have up to */
	SAI_POOL_REC_OFFER,		/* data: '\n'-separated names we have */
	SAI_POOL_REC_PUT,		/* name, data: the content */
	SAI_POOL_REC_REPLACE,		/* name: sub only, data: u64 BE base
					 * cursor then '\n'-separated names in
					 * sub to keep, see README-pool.md */

	/* server -> builder */

	SAI_POOL_REC_ENTRY	= 0x81,	/* name, data: the content */
	SAI_POOL_REC_DEAD,		/* name: the entry was removed */
	SAI_POOL_REC_PULL_END,		/* data: u64 BE cursor now */
	SAI_POOL_REC_WANT,		/* data: '\n'-separated offered names
					 * the server doesn't have */
	SAI_POOL_REC_ACK,		/* name: of the PUT, or sub of the
					 * REPLACE, that was stored */
};

/*
 * Browser -> sai-web -> sai-server: an admin changes a findings group, see
 * s-findings.c.  op is "ack", "fixed", "wontfix" or "reopen".
 */
typedef struct sai_findingset {
	lws_dll2_t			list;
	char				repo[65];
	char				pool[33];
	char				group[17];
	char				op[16];
} sai_findingset_t;

typedef struct sai_pool_hello {
	char				task_uuid[65];
	char				nonce[33];
} sai_pool_hello_t;

typedef struct sai_pool_rec_hdr {
	uint32_t			len;
	uint16_t			name_len;
	uint8_t				type;
	uint8_t				ns;
} sai_pool_rec_hdr_t;

extern const lws_struct_map_t lsm_pool_hello[2], lsm_schema_pool_hello[1],
				lsm_findingset[4];

/*
 * Inputs: the builder of a task whose configuration runs "after" another
 * fetches the artifacts of the task it ran after, before its first step.  See
 * READMEs/README-sai-json.md.
 *
 * Like a pool sync, the builder opens a connection to sai-server's /builder
 * endpoint for it, proves the link key, then sends the same task + upload
 * nonce hello as a pool sync, but with SAI_INPUTS_SCHEMA: it's its own task's,
 * the server decides whose artifacts it gets from that.  After that only the
 * server sends: for each artifact, a sai_input_t JSON message with its name
 * and length, then that many bytes in binary messages; then a last sai_input_t
 * with end set, saying how many it sent, or why it couldn't.
 */

#define SAI_INPUTS_SCHEMA	"com.warmcat.sai.inputs"
#define SAI_INPUT_SCHEMA	"com.warmcat.sai.input"

typedef struct sai_input {
	lws_dll2_t			list;	/* not used, for schema mapping */
	char				name[65];
	char				err[128];
	uint64_t			len;
	int				count;
	int				end;
} sai_input_t;

extern const lws_struct_map_t lsm_schema_inputs_hello[1], lsm_input[5],
				lsm_schema_input[1];

/* an artifact name that's safe to be a file name on any builder */
int
sai_input_name_ok(const char *name);

/*
 * Fleet logs, see READMEs/README-logs.md.
 *
 * Each sai daemon ships the lws log lines it emits to sai-server with an lws
 * log shipper (lws-log-ship.h), and sai-server keeps them, its own too, with
 * the lws-log-ingest plugin, which keeps sai's daemons always in a window.
 * sai-web reads the plugin's db.  Lines are tagged with the job dir name of
 * the build they're about, see saicom_fleetlog_tagger().
 */

/* src/common/c-fleetlog.c */

/*
 * Start keeping our log lines, from now until they're linked somewhere with
 * saicom_fleetlog_link().  kind is eg "sai-builder" and host the name the
 * source goes by, eg a sai-virt VM's name.  The vhost's client tls is used.
 */
int
saicom_fleetlog_create(struct lws_vhost *vh, const char *kind,
		       const char *host);

/*
 * Send them, and those to come, to the sai-server that link_url is our
 * existing link to, authenticated by the link key
 */
int
saicom_fleetlog_link(const char *link_url, const char *link_key);

/*
 * Ship as host from now on: a sai-virt VM's builder starts shipping under
 * the host name in its conf, so what happens before sai-virt tells it which
 * VM it is isn't lost, and takes the VM's name once it knows it
 */
void
saicom_fleetlog_set_host(const char *host);

void
saicom_fleetlog_destroy(void);

/*
 * A build's 8-hex name, its job dir on the builder and its tag in the fleet
 * logs, is the last 8 hex of its 64-hex task uuid.  Not any of the first 32:
 * they are the event's uuid, the same for every task of the event.
 */
#define SAI_TASK_UUID_LEN		64
#define SAI_BUILD_HASH_LEN		8
#define SAI_BUILD_HASH_OFS		(SAI_TASK_UUID_LEN - SAI_BUILD_HASH_LEN)

/*
 * The lws log shipper tagger for sai: a line is about the build whose job dir
 * name, "xxxxxxxx", is in its "[b:xxxxxxxx]" or "[b:xxxxxxxx/rN]" tag, or
 * the last 8 of whose task uuid it mentions.  Every sai process that ships
 * lines, or hosts the ingestor, sets it.
 */
int
saicom_fleetlog_tagger(const char *line, size_t len, char *tag,
		       size_t tag_len);

/*
 * The job dir name a log line is about, from its "[b:xxxxxxxx]" or
 * "[b:xxxxxxxx/rN]" tag.  Returns 0 and sets hash (9 chars) and *run (or -1)
 * if it has one.
 */
int
saicom_fleetlog_parse_tag(const char *line, size_t len, char *hash, int *run);

/*
 * The first task uuid, 64 hex of either case, in a log line: returns 0 and
 * sets uuid (65 chars, as it was) and hash, its job dir name in lowercase (9
 * chars) if there is one
 */
int
saicom_fleetlog_find_task_uuid(const char *line, size_t len, char *uuid,
			       char *hash);

/*
 * A fleet log line's tag, "xxxxxxxx" or "xxxxxxxx/rN", as the job dir name
 * (9 chars) and run (or -1).  Returns 0 if it's a sai build tag.
 */
int
saicom_fleetlog_split_tag(const char *tag, char *hash, int *run);

/* src/common/c-pool.c */

int
sai_pool_name_ok(const char *name);

int
sai_pool_sub_ok(const char *sub, size_t len);

int
sai_pool_entry_name_ok(int ns, const char *name, size_t len);

int
sai_pool_content_matches(const uint8_t *data, size_t len, const char *sha1hex);

void
sai_pool_rec_hdr_write(uint8_t *p, int type, int ns, size_t name_len,
		       size_t len);

void
sai_pool_rec_hdr_read(const uint8_t *p, sai_pool_rec_hdr_t *h);

size_t
sai_pool_rec_max(int ns, int type);

void
sai_pool_db_path(char *buf, size_t len, const char *lhs, const char *repo,
		 const char *pool);

void
sai_pool_u64_write(uint8_t *p, uint64_t v);

uint64_t
sai_pool_u64_read(const uint8_t *p);

/*
 * Problems, see READMEs/README-problems.md
 *
 * When a real (not idle) task's run ends, sai-server reads back its log and
 * picks out the warnings and errors from configuring, compiling and linking,
 * and the tests that failed, including those that passed on a retry.  Each
 * is a sai_problem_t in the event db's "problems" table, and each run read is
 * a sai_problem_run_t in "problem_runs", even when it found nothing, so we
 * know how many builds were clean.
 *
 * sai-web groups the event's problems, from all the runs of all its tasks,
 * by where in the code they are, so the same problem reported differently
 * by different compilers is one entry, and says which builds it affects and
 * how often.
 */

/* bump when the parser finds different things, the runs are read again */
#define SAI_PROBLEMS_PARSER_VERSION		2

typedef enum {
	SAI_PROB_PHASE_CONFIG,
	SAI_PROB_PHASE_BUILD,
	SAI_PROB_PHASE_LINK,
	SAI_PROB_PHASE_TEST,
	SAI_PROB_PHASE_OTHER,
} sai_problem_phase_t;

/* in order of how bad it is */
typedef enum {
	SAI_PROB_SEV_WARNING,
	SAI_PROB_SEV_FLAKY,	/* a test that failed, but then passed */
	SAI_PROB_SEV_ERROR,
} sai_problem_sev_t;

typedef struct sai_problem {
	lws_dll2_t			list;
	uint64_t			uid;
	char				task_uuid[65];
	char				platform[96];
	char				taskname[96];
	char				builder_name[96];
	char				tool[16];	/* "cc", "msvc", "rustc", "ctest"... */
	char				file[192];	/* relative to the checkout */
	char				code[96];	/* eg, -Wfoo, C4244, E0425, test name */
	char				subject[128];	/* the first thing it quoted */
	char				msg[256];
	/* what the same problem in another event is found by */
	char				hkey[256];
	const char			*excerpt;	/* the start of its log stanza */
	uint64_t			started;	/* its run's, unix time */
	int				run;
	int				phase;		/* sai_problem_phase_t */
	int				severity;	/* sai_problem_sev_t */
	int				line;
	int				col;
	/* the line in its run's log, as the browser numbers them */
	int				log_line;
	int				log_lines;
	int				count;		/* times seen in the run */
	/* tests: how many times it ran in the run, and failed */
	int				attempts;
	int				fails;
} sai_problem_t;

typedef struct sai_problem_run {
	lws_dll2_t			list;
	uint64_t			uid;
	char				task_uuid[65];
	char				platform[96];
	char				taskname[96];
	char				builder_name[96];
	/* "\n"-separated, with one at each end, so "\nname\n" finds one */
	const char			*tests_passed;
	uint64_t			started;
	int				run;
	int				state;		/* SAIES_SUCCESS or SAIES_FAIL */
	int				version;	/* SAI_PROBLEMS_PARSER_VERSION */
	int				problems;
	int				dropped;	/* over the limit we keep */
} sai_problem_run_t;

extern const lws_struct_map_t lsm_schema_sq3_map_problem[1],
			      lsm_schema_sq3_map_problem_brief[1],
			      lsm_schema_sq3_map_problem_run[1];

struct sai_problems_parser;

/* c-problems.c: reading one run's log */

struct sai_problems_parser *
sai_problems_parser_create(const sai_task_t *t);

void
sai_problems_parser_destroy(struct sai_problems_parser **pp);

/* one log row, base64 decoded, in uid order */
void
sai_problems_parser_feed(struct sai_problems_parser *pp, int channel,
			 const char *buf, size_t len);

/* after the last row: run_failed is set if the run ended with SAIES_FAIL */
void
sai_problems_parser_finish(struct sai_problems_parser *pp, int run_failed);

lws_dll2_owner_t *
sai_problems_parser_results(struct sai_problems_parser *pp);

/* fills in everything but uid, tests_passed points into the parser */
void
sai_problems_parser_run(struct sai_problems_parser *pp, sai_problem_run_t *pr);

/* the path relative to the checkout, with '/' */
int
sai_problems_norm_path(char *dest, size_t len, const char *path);

/* lowercase, without what it quoted or any numbers, for comparing messages */
void
sai_problems_msg_shape(char *dest, size_t len, const char *msg);

/* the symbol without the platform's decorations, eg, a leading '_' */
void
sai_problems_norm_sym(char *dest, size_t len, const char *sym);

/* c-problems-summary.c: what an event's problems add up to */

typedef struct sai_problem_hist {
	unsigned int			events;	/* other events it was in */
	unsigned int			of;	/* events looked at */
	uint64_t			first;
	uint64_t			last;
	/*
	 * Of the events of the same branch before this one, newest first, how
	 * many in a row it was in too.  It's fresh if it was in none of the
	 * ones before those, and there were some it wasn't in: it's new.
	 */
	unsigned int			recent;
	char				fresh;
} sai_problem_hist_t;

/* returns 0 and fills *h if what's in the history is known, even nothing */
typedef int (*sai_problem_hist_cb)(void *opaque, const char *hkey,
				   sai_problem_hist_t *h);

typedef struct sai_problems_summary_info {
	const char			*event_uuid;
	/* the event's real tasks, the latest run of each, sai_task_t */
	const lws_dll2_owner_t		*tasks;
	const lws_dll2_owner_t		*problems;	/* sai_problem_t */
	const lws_dll2_owner_t		*runs;		/* sai_problem_run_t */
	sai_problem_hist_cb		hist;
	void				*hist_opaque;
} sai_problems_summary_info_t;

/* JSON for the browser, *out is malloc'd */
int
sai_problems_summary_json(const sai_problems_summary_info_t *i, char **out,
			  size_t *out_len);

/*
 * c-conf.c: create the context and vhosts from an lwsws-style config dir.
 * info must be zeroed and passed through lws_cmdline_option_handle_builtin()
 * by the caller first.
 */
struct lws_context *
sai_lws_context_from_json(const char *config_dir,
			  struct lws_context_creation_info *info,
			  const struct lws_protocols **pprotocols,
			  const char *jpol);
