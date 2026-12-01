/*
 * Sai server - ./src/server/s-occupation.c
 *
 * Copyright (C) 2019 - 2026 Andy Green <andy@warmcat.com>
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
 * Job dir occupation
 *
 * A task's steps run one after another in the same job dir on the builder
 * that took its first step, and the builder must not reclaim that dir for
 * disk space while the task still has steps to come, including between steps
 * and while the task is paused or rewound to run a step again.
 *
 * So the task's row records until when its builder may keep the job dir,
 * occupied_until, and when the step that set it was taken, occupied_from.
 * Each step the builder accepts renews it from then, and it's cleared when the
 * task ends, or is unbound from the builder, eg, reset to run again from the
 * start.
 *
 * How long a step may run is the builder's to say: it stops one that runs past
 * its build-timeout-secs, and tells us that limit with its platforms.  So the
 * occupation lasts that long and SAIS_JOBDIR_GRACE_SECS more, for the builder
 * to stop the step and tell us, and never less than SAIS_JOBDIR_OCCUPY_SECS,
 * which also covers a builder too old to say.  The builder's own limit always
 * comes first, and this is only for a step the builder has lost track of.
 *
 * A step that has not finished by the time the occupation runs out has taken
 * too long: the task fails, and its builder is told to kill the step and, once
 * it has stopped, erase the job dir.  So does a task whose builder has been
 * refusing its next step for that long, which the log says as that rather
 * than as the finished step overrunning.  A paused task is left alone, it is
 * waiting for someone to resume or cancel it.
 *
 * Why a task between steps didn't take its next step is told apart in the log:
 * its builder refusing it, the planner holding it back for the load on its
 * machine to fall, or it never being offered at all, eg, its builder marked
 * busy.  What happened to the next step's offers is kept for that, in memory
 * only, from the first time it's held, offered or refused until the task
 * moves on from between steps.
 *
 * A run that was replaced by a newer one, eg, retried after its builder
 * disconnected, has ended too, and is marked cancelled when that happens.
 * Older servers left such runs looking like they were still going, so the
 * check also ends any of those it finds.
 */

#include <libwebsockets.h>

#include "s-private.h"

#define SAIS_JOBDIR_OCCUPY_SECS		(2 * 3600)
#define SAIS_JOBDIR_GRACE_SECS		(15 * 60)
#define SAIS_OCCUPATION_CHECK_US	(5 * 60 * LWS_US_PER_SEC)

typedef struct {
	lws_dll2_t		list;
	char			uuid[65];
	char			builder_name[96];
	uint64_t		occupied_until;
	uint64_t		occupied_from;
	int			step;
	int			state;
} sais_overdue_t;

/* what became of the offers of a task's next step, while it's between steps */

typedef struct {
	lws_dll2_t		list;
	char			uuid[65];
	int			step;		/* 1-based, the step it's to take */
	unsigned int		held, offered, refused;
	time_t			last_held, last_offered, last_refused;
	int			refused_reason;
} sais_next_t;

static sais_next_t *
sais_occupation_next(struct vhd *vhd, const char *task_uuid, int step,
		     int create)
{
	sais_next_t *n;

	lws_start_foreach_dll(struct lws_dll2 *, p, vhd->next_owner.head) {
		n = lws_container_of(p, sais_next_t, list);

		if (!strcmp(n->uuid, task_uuid)) {
			if (create && n->step != step) {
				/* a different step: what went before is moot */
				n->step		= step;
				n->held		= 0;
				n->offered	= 0;
				n->refused	= 0;
			}
			return n;
		}
	} lws_end_foreach_dll(p);

	if (!create)
		return NULL;

	n = malloc(sizeof(*n));
	if (!n)
		return NULL;
	memset(n, 0, sizeof(*n));
	lws_strncpy(n->uuid, task_uuid, sizeof(n->uuid));
	n->step = step;
	lws_dll2_add_tail(&n->list, &vhd->next_owner);

	return n;
}

void
sais_occupation_next_held(struct vhd *vhd, const char *task_uuid, int step)
{
	sais_next_t *n = sais_occupation_next(vhd, task_uuid, step, 1);

	if (n) {
		n->held++;
		n->last_held = (time_t)lws_now_secs();
	}
}

void
sais_occupation_next_offered(struct vhd *vhd, const char *task_uuid, int step)
{
	sais_next_t *n = sais_occupation_next(vhd, task_uuid, step, 1);

	if (n) {
		n->offered++;
		n->last_offered = (time_t)lws_now_secs();
	}
}

void
sais_occupation_next_refused(struct vhd *vhd, const char *task_uuid, int step,
			     int reason)
{
	sais_next_t *n = sais_occupation_next(vhd, task_uuid, step, 1);

	if (n) {
		n->refused++;
		n->last_refused = (time_t)lws_now_secs();
		n->refused_reason = reason;
	}
}

/* it took its next step, or is over: either way, not between steps now */

void
sais_occupation_next_forget(struct vhd *vhd, const char *task_uuid)
{
	sais_next_t *n = sais_occupation_next(vhd, task_uuid, 0, 0);

	if (n) {
		lws_dll2_remove(&n->list);
		free(n);
	}
}

void
sais_occupation_destroy(struct vhd *vhd)
{
	lws_start_foreach_dll_safe(struct lws_dll2 *, p, p1,
				   vhd->next_owner.head) {
		sais_next_t *n = lws_container_of(p, sais_next_t, list);

		lws_dll2_remove(&n->list);
		free(n);
	} lws_end_foreach_dll_safe(p, p1);
}

static void
sais_occupation_date(char *buf, size_t len, time_t t)
{
	if (lws_http_date_render_from_unix(buf, len, &t))
		lws_strncpy(buf, "?", len);
}

/*
 * Why the task's next step wasn't taken, as far as we know: what became of
 * its offers, and how its builder stands with us now
 */

static void
sais_occupation_why_next(struct vhd *vhd, const char *task_uuid,
			 const char *builder_name, int step, char *buf,
			 size_t len)
{
	sais_next_t *n = sais_occupation_next(vhd, task_uuid, step, 0);
	char d1[40], d2[40], *p = buf, *end = buf + len;
	sai_plat_t *sp;

	buf[0] = '\0';

	if (n && n->step != step)
		n = NULL;

	if (n && n->refused) {
		sais_occupation_date(d1, sizeof(d1), n->last_refused);
		p += lws_snprintf(p, lws_ptr_diff_size_t(end, p),
			"its builder was offered it %u times and refused it "
			"%u times, the last at %s, for %s", n->offered,
			n->refused, d1,
			n->refused_reason == SAI_TASK_REASON_RESOURCES ?
				"lack of resources" : "being busy");
		if (n->held) {
			sais_occupation_date(d2, sizeof(d2), n->last_held);
			p += lws_snprintf(p, lws_ptr_diff_size_t(end, p),
				"; the planner held it back %u times, the "
				"last at %s", n->held, d2);
		}
	} else if (n && n->held) {
		sais_occupation_date(d1, sizeof(d1), n->last_held);
		p += lws_snprintf(p, lws_ptr_diff_size_t(end, p),
			"the planner held it back for the load on its machine "
			"to fall %u times, the last at %s, ", n->held, d1);
		if (n->offered) {
			sais_occupation_date(d2, sizeof(d2), n->last_offered);
			p += lws_snprintf(p, lws_ptr_diff_size_t(end, p),
				"and its builder was offered it %u times "
				"without refusing it, the last at %s",
				n->offered, d2);
		} else
			p += lws_snprintf(p, lws_ptr_diff_size_t(end, p),
				"and its builder was never offered it");
	} else if (n && n->offered) {
		sais_occupation_date(d1, sizeof(d1), n->last_offered);
		p += lws_snprintf(p, lws_ptr_diff_size_t(end, p),
			"its builder was offered it %u times without refusing "
			"it, the last at %s", n->offered, d1);
	} else
		p += lws_snprintf(p, lws_ptr_diff_size_t(end, p),
			"its builder was never offered it");

	/* and what's keeping anything from being offered to it now */

	sp = builder_name[0] ? sais_builder_from_uuid(vhd, builder_name) : NULL;
	if (!sp || !sp->wsi)
		lws_snprintf(p, lws_ptr_diff_size_t(end, p),
			     "; the builder isn't connected");
	else if (sp->powering_down)
		lws_snprintf(p, lws_ptr_diff_size_t(end, p),
			     "; the builder is powering down");
	else if (sp->busy == SAIS_BUSY_ALL)
		lws_snprintf(p, lws_ptr_diff_size_t(end, p),
			     "; the builder refused a step and hasn't said "
			     "it has room since");
	else if (sp->busy == SAIS_BUSY_NEW)
		lws_snprintf(p, lws_ptr_diff_size_t(end, p),
			     "; the builder refused a new task, and hasn't "
			     "said it has room since");
}

/* until when a step the builder sp accepts now has the task's job dir */

uint64_t
sais_occupation_until(const sai_plat_t *sp)
{
	uint64_t secs = SAIS_JOBDIR_OCCUPY_SECS;

	if (sp && (uint64_t)sp->step_timeout_secs + SAIS_JOBDIR_GRACE_SECS >
									secs)
		secs = (uint64_t)sp->step_timeout_secs + SAIS_JOBDIR_GRACE_SECS;

	return (uint64_t)lws_now_secs() + secs;
}

/* end superseded runs, and collect tasks whose occupation ran out */

static void
sais_occupation_event(struct vhd *vhd, const char *event_uuid,
		      lws_dll2_owner_t *overdue)
{
	sqlite3 *pdb = NULL;
	sqlite3_stmt *sm;
	char q[512];

	if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
				     vhd->sqlite3_path_lhs, event_uuid, 0,
				     &pdb))
		return;

	lws_snprintf(q, sizeof(q),
		     "UPDATE tasks SET state=%d, occupied_until=0 WHERE "
		     "state NOT IN (%d, %d, %d, %d, %d) AND run < (SELECT "
		     "max(run) FROM tasks t2 WHERE t2.uuid = tasks.uuid)",
		     SAIES_CANCELLED, SAIES_SUCCESS, SAIES_FAIL,
		     SAIES_CANCELLED, SAIES_DELETED, SAIES_YIELDED);
	sai_sqlite3_statement(pdb, q, "end superseded runs");

	lws_snprintf(q, sizeof(q),
		     "SELECT uuid, builder_name, build_step, occupied_until, "
		     "state, occupied_from FROM tasks WHERE "
		     "occupied_until != 0 AND occupied_until < %llu AND "
		     "state IN (%d, %d, %d, %d) AND run=(SELECT max(run) "
		     "FROM tasks t2 WHERE t2.uuid = tasks.uuid)",
		     (unsigned long long)lws_now_secs(), SAIES_WAITING,
		     SAIES_PASSED_TO_BUILDER, SAIES_BEING_BUILT,
		     SAIES_STEP_SUCCESS);

	if (sqlite3_prepare_v2(pdb, q, -1, &sm, NULL) == SQLITE_OK) {
		while (sqlite3_step(sm) == SQLITE_ROW) {
			const char *u = (const char *)sqlite3_column_text(sm, 0),
				   *b = (const char *)sqlite3_column_text(sm, 1);
			sais_overdue_t *od;

			if (!u)
				continue;

			od = malloc(sizeof(*od));
			if (!od)
				break;
			memset(od, 0, sizeof(*od));
			lws_strncpy(od->uuid, u, sizeof(od->uuid));
			if (b)
				lws_strncpy(od->builder_name, b,
					    sizeof(od->builder_name));
			od->step = sqlite3_column_int(sm, 2);
			od->occupied_until = (uint64_t)sqlite3_column_int64(sm, 3);
			od->state = sqlite3_column_int(sm, 4);
			od->occupied_from = (uint64_t)sqlite3_column_int64(sm, 5);
			lws_dll2_add_tail(&od->list, overdue);
		}
		sqlite3_finalize(sm);
	}

	sai_event_db_close(&vhd->sqlite3_cache, &pdb);
}

void
sais_occupation_cb(lws_sorted_usec_list_t *sul)
{
	struct vhd *vhd = lws_container_of(sul, struct vhd, sul_occupation);
	lws_dll2_owner_t o, overdue;
	struct lwsac *ac = NULL;
	int n;

	lws_dll2_owner_clear(&overdue);

	/* the events that still have tasks to finish */

	n = lws_struct_sq3_deserialize(vhd->server.pdb,
			" and (state != 3 and state != 4 and state != 5 and "
			"state != 7)", NULL, lsm_schema_sq3_map_event, &o,
			&ac, 0, 100);
	if (n >= 0 && o.head) {
		lws_start_foreach_dll(struct lws_dll2 *, pe, o.head) {
			sai_event_t *e = lws_container_of(pe, sai_event_t, list);

			sais_occupation_event(vhd, e->uuid, &overdue);

		} lws_end_foreach_dll(pe);
	}
	lwsac_free(&ac);

	/* dealing with them writes to the event dbs, so do it after */

	lws_start_foreach_dll_safe(struct lws_dll2 *, p, p1, overdue.head) {
		sais_overdue_t *od = lws_container_of(p, sais_overdue_t, list);
		char taken[40], until[40], now[40], why[512];
		time_t t;

		/*
		 * Server lines in the task log are stamped next to the
		 * builder's last line, since the log is on the builder's clock,
		 * not when they happened.  So say when, on our own clock, the
		 * step was taken, until when it had the job dir, and when we
		 * gave up on it.
		 */
		t = (time_t)od->occupied_from;
		if (!od->occupied_from ||
		    lws_http_date_render_from_unix(taken, sizeof(taken), &t))
			lws_strncpy(taken, "?", sizeof(taken));
		t = (time_t)od->occupied_until;
		if (lws_http_date_render_from_unix(until, sizeof(until), &t))
			lws_strncpy(until, "?", sizeof(until));
		t = (time_t)lws_now_secs();
		if (lws_http_date_render_from_unix(now, sizeof(now), &t))
			lws_strncpy(now, "?", sizeof(now));

		/*
		 * Between steps, the step it took finished; it's the next one
		 * that hasn't been taken all this time, which is what to say,
		 * and why, not that the finished step overran
		 */
		if (od->state == SAIES_STEP_SUCCESS) {
			sais_occupation_why_next(vhd, od->uuid,
						 od->builder_name,
						 od->step + 1, why,
						 sizeof(why));

			lwsl_notice("%s: task %s between steps %d and %d on %s "
				    "overran its job dir occupation (taken %s, "
				    "until %s, now %s): %s, failing it\n",
				    __func__, od->uuid, od->step, od->step + 1,
				    od->builder_name, taken, until, now, why);

			sais_task_logf(vhd, od->uuid, "step %d wasn't taken: %s",
				       od->step + 1, why);
			sais_task_logf(vhd, od->uuid,
				"builder %s took step %d at %s, which gave it "
				"this task's job dir until %s; at %s it has not "
				"taken step %d: failing the task, and having the "
				"builder erase the job dir",
				od->builder_name[0] ? od->builder_name : "(none)",
				od->step, taken, until, now, od->step + 1);
		} else {
			lwsl_notice("%s: task %s step %d on %s overran its job "
				    "dir occupation (taken %s, until %s, now "
				    "%s), failing it\n", __func__, od->uuid,
				    od->step, od->builder_name, taken, until,
				    now);

			sais_task_logf(vhd, od->uuid,
				"builder %s took step %d at %s, which gave it "
				"this task's job dir until %s; at %s the step "
				"still has not finished: failing the task, and "
				"having the builder stop it and erase the job "
				"dir",
				od->builder_name[0] ? od->builder_name : "(none)",
				od->step, taken, until, now);
		}

		sais_task_stop_on_builders(vhd, od->uuid,
					   SAIS_STOP_KILLED | SAIS_STOP_ERASE);

		/* this ends the occupation */
		if (sais_set_task_state(vhd, od->uuid, SAIES_FAIL, 0, 0))
			lwsl_notice("%s: task state update failed, possibly "
				    "event deleted\n", __func__);

		lws_dll2_remove(&od->list);
		free(od);
	} lws_end_foreach_dll_safe(p, p1);

	lws_sul_schedule(vhd->context, 0, &vhd->sul_occupation,
			 sais_occupation_cb, SAIS_OCCUPATION_CHECK_US);
}
