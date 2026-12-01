/*
 * Sai server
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
 */

#include <libwebsockets.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <assert.h>
#include <limits.h>

#include "s-private.h"

/*
 * Count the build steps the builder will split "build" into: one per line,
 * plus the git mirror and checkout steps that precede them.
 */
int
sais_task_build_step_count(const char *build)
{
	const char *p = build;
	int c = 2; /* git mirror and checkout */

	if (!build || !build[0])
		return c;

	c++;
	while (*p)
		if (*p++ == '\n')
			c++;
	if (build[strlen(build) - 1] == '\n')
		c--;

	return c;
}

/*
 * Finish and insert a task as a new row in an event's database.
 *
 * The caller has already set the per-configuration strings (platform,
 * taskname, build, packages, artifacts...); this fills in everything that is
 * derived from the event or must be freshly minted per task: uuids, artifact
 * nonces, uid, the repo / ref / hash pointers used in the offer, and the step
 * count.  Shared by the hook notification path (one task per platform per
 * configuration) and the ad-hoc clone path (one task).
 */
int
sais_task_insert(struct lws_context *cx, sqlite3 *pdb, sai_event_t *e,
		 sai_task_t *t, int uid)
{
	lws_dll2_owner_t owner;

	/*
	 * task uuid is the event uuid and another random 32 chars, so you
	 * can always recover the related event uuid from the task uuid
	 */
	memcpy(t->uuid, e->uuid, 32);
	sai_uuid16_create(cx, t->uuid + 32);
	lws_strncpy(t->event_uuid, e->uuid, sizeof(t->event_uuid));
	t->uid = uid;

	/*
	 * This is basically a secret that anything trying to upload an
	 * artifact for the task must provide to authenticate.
	 */
	sai_uuid16_create(cx, t->art_up_nonce);
	/*
	 * An unrelated secret that anything trying to download an artifact
	 * for the task must provide to identify it.
	 */
	sai_uuid16_create(cx, t->art_down_nonce);

	t->git_repo_url		= e->repo_fetchurl;
	t->repo_name		= e->repo_name;
	t->git_ref		= e->ref;
	t->git_hash		= e->hash;
	t->build_step_count	= sais_task_build_step_count(t->build);
	/* the planner sets each step's own when it's offered, see s-planner.c */
	t->parallel		= 2;

	e->last_updated = (unsigned long long)lws_now_secs();
	e->state = SAIES_WAITING;

	lws_dll2_clear(&t->list);
	lws_dll2_owner_clear(&owner);
	lws_dll2_add_head(&t->list, &owner);

	return lws_struct_sq3_serialize(pdb, lsm_schema_sq3_map_task, &owner,
					(uint32_t)uid);
}

int
sais_bind_task_to_builder(struct vhd *vhd, const char *builder_name,
			  const char *builder_uuid, const char *task_uuid)
{
	char update[512], esc[96], esc1[96], esc2[96], event_uuid[33];
	struct lwsac *ac = NULL;
	sai_event_t *e = NULL;
	lws_dll2_owner_t o;
	int n, r = 1;

	/*
	 * Extract the event uuid from the task uuid
	 */

	sai_task_uuid_to_event_uuid(event_uuid, task_uuid);

	/*
	 * Look up the task's event in the event database...
	 */

	lws_dll2_owner_clear(&o);
	lws_sql_purify(esc1, event_uuid, sizeof(esc1));
	lws_snprintf(esc2, sizeof(esc2), " and uuid='%s'", esc1);
	n = lws_struct_sq3_deserialize(vhd->server.pdb, esc2, NULL,
				       lsm_schema_sq3_map_event, &o, &ac, 0, 1);
	if (n < 0 || !o.head) {
		lwsl_err("%s: failed to get task_uuid %s\n", __func__, esc1);
		goto bail;
	}

	e = lws_container_of(o.head, sai_event_t, list);

	/*
	 * Open the event-specific database on the temporary event object
	 */

	if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
			      vhd->sqlite3_path_lhs, event_uuid, 0, (sqlite3 **)&e->pdb)) {
		lwsl_err("%s: unable to open event-specific database\n",
				__func__);

		return -1;
	}

	if (builder_name)
		lws_sql_purify(esc, builder_name, sizeof(esc));
	else
		esc[0] = '\0';

	if (builder_uuid)
		lws_sql_purify(esc1, builder_uuid, sizeof(esc1));
	else
		esc1[0] = '\0';
	lws_sql_purify(esc2, task_uuid, sizeof(esc2));

	/*
	 * Update the task by uuid, in the event-specific database
	 */

	/* a task bound to no builder occupies no builder's job dir */
	lws_snprintf(update, sizeof(update),
		"update tasks set builder='%s',builder_name='%s'%s where uuid='%s' and run=(select max(run) from tasks where uuid='%s')",
		 esc1, esc, builder_name ? "" : ",occupied_until=0",
		 esc2, esc2);

	if (sqlite3_exec((sqlite3 *)e->pdb, update, NULL, NULL, NULL) != SQLITE_OK) {
		lwsl_err("%s: %s: %s: fail\n", __func__, update,
			 sqlite3_errmsg(vhd->server.pdb));
		goto bail;
	}

	r = 0;

bail:
	if (e)
		sai_event_db_close(&vhd->sqlite3_cache, (sqlite3 **)&e->pdb);
	lwsac_free(&ac);

	return r;
}

int
sais_set_task_state(struct vhd *vhd, const char *task_uuid,
		    sai_event_state_t state, uint64_t started, uint64_t duration)
{
	char update[512], esc1[96], esc2[96], esc3[32], esc4[32], event_uuid[33],
	     after_name[96];
	sai_event_state_t oes, sta, task_ostate, asked = state;
	unsigned int count = 0, count_good = 0, count_bad = 0;
	int idle = 0, gate_cancelled = 0, gate_release = 0;
	uint64_t started_orig = started;
	struct lwsac *ac = NULL;
	sai_event_t *e = NULL;
	lws_dll2_owner_t o;
	int n;

	/*
	 * Extract the event uuid from the task uuid
	 */

	sai_task_uuid_to_event_uuid(event_uuid, task_uuid);

	/*
	 * Look up the task's event in the event database...
	 */

	lws_dll2_owner_clear(&o);
	lws_sql_purify(esc1, event_uuid, sizeof(esc1));
	lws_snprintf(esc2, sizeof(esc2), " and uuid='%s'", esc1);
	n = lws_struct_sq3_deserialize(vhd->server.pdb, esc2, NULL,
				       lsm_schema_sq3_map_event, &o, &ac, 0, 1);
	if (n < 0 || !o.head) {
		lwsl_err("%s: failed to get task_uuid %s\n", __func__, esc1);
		goto bail;
	}

	e = lws_container_of(o.head, sai_event_t, list);
	oes = e->state;

	/*
	 * Open the event-specific database on the temporary event object
	 */

	if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
			      vhd->sqlite3_path_lhs, event_uuid, 0, (sqlite3 **)&e->pdb)) {
		lwsl_err("%s: unable to open event-specific database\n",
				__func__);

		return -1;
	}

	lws_sql_purify(esc2, task_uuid, sizeof(esc2));

	esc3[0] = esc4[0] = '\0';

	/*
	 * grab the current state of it for seeing if it changed
	 */
	lws_snprintf(update, sizeof(update),
		     "select state from tasks where uuid='%s' order by run desc limit 1", esc2);
	if (sqlite3_exec((sqlite3 *)e->pdb, update,
			 sql3_get_integer_cb, &task_ostate, NULL) != SQLITE_OK) {
		lwsl_err("%s: %s: %s: fail\n", __func__, update,
			 sqlite3_errmsg(vhd->server.pdb));
		goto bail;
	}

	lws_snprintf(update, sizeof(update),
		     "select idle from tasks where uuid='%s' order by run desc limit 1", esc2);
	if (sqlite3_exec((sqlite3 *)e->pdb, update,
			 sql3_get_integer_cb, &idle, NULL) != SQLITE_OK)
		idle = 0;

	if (task_ostate == SAIES_PAUSED &&
	    (state == SAIES_BEING_BUILT || state == SAIES_PASSED_TO_BUILDER ||
	     state == SAIES_STEP_SUCCESS || state == SAIES_FAIL ||
	     state == SAIES_CANCELLED || state == SAIES_SUCCESS))
		state = SAIES_PAUSED;

	/*
	 * A task that runs after another only waits to be built once that
	 * one succeeded, whatever asked for it to wait, see s-gate.c
	 */
	after_name[0] = '\0';
	if (state == SAIES_WAITING && !idle) {
		state = sais_task_gate_state((sqlite3 *)e->pdb, task_uuid,
					     after_name, sizeof(after_name));
		gate_cancelled = state == SAIES_CANCELLED;
	}

	if (started) {
		if (started == 1)
			lws_snprintf(esc3, sizeof(esc3), ",started=0,started_us=0");
		else
			lws_snprintf(esc3, sizeof(esc3), ",started=%llu",
			     (unsigned long long)started);
	}
	if (duration) {
		if (duration == 1)
			duration = 0;
		lws_snprintf(esc4, sizeof(esc4), ",duration=%llu",
			     (unsigned long long)duration);
	}

	/*
	 * Update the task by uuid, in the event-specific database
	 */

	/*
	 * A task that is over no longer occupies its job dir: a failed one's is
	 * left for inspection, but that is for the builder's housekeeping
	 */
	lws_snprintf(update, sizeof(update),
		"update tasks set state=%d%s%s%s%s where uuid='%s' and run=(select max(run) from tasks where uuid='%s')", state,
		esc3, esc4, asked == SAIES_WAITING && started_orig == 1 ?
						",build_step=0" : "",
		state == SAIES_SUCCESS || state == SAIES_FAIL ||
		state == SAIES_CANCELLED ? ",occupied_until=0" : "",
		esc2, esc2);

	if (sqlite3_exec((sqlite3 *)e->pdb, update, NULL, NULL, NULL) != SQLITE_OK) {
		lwsl_err("%s: %s: %s: fail\n", __func__, update,
			 sqlite3_errmsg(vhd->server.pdb));
		goto bail;
	}

	/* it took its next step, or isn't between steps any more */
	if (state != SAIES_STEP_SUCCESS)
		sais_occupation_next_forget(vhd, task_uuid);

	/*
	 * We tell interested parties about logs separately.  So there's only
	 * something to tell about change to task state if he literally changed
	 * the state
	 */

	if (state != task_ostate) {

		if ((state == SAIES_PASSED_TO_BUILDER ||
		     state == SAIES_BEING_BUILT) &&
		    !vhd->sul_activity.list.owner)
			lws_sul_schedule(vhd->context, 0, &vhd->sul_activity,
					 sais_activity_cb, 1 * LWS_US_PER_SEC);

		lwsl_notice("%s: seen task [%s st %d -> %d\n", __func__,
				task_uuid, task_ostate, state);

		sais_taskchange(vhd->h_ss_websrv, task_uuid, state);

		if (state == SAIES_SUCCESS || state == SAIES_FAIL ||
		    state == SAIES_CANCELLED || state == SAIES_YIELDED)
			lws_sul_schedule(vhd->context, 0, &vhd->sul_central,
					 sais_central_cb, 1);

		if (state != SAIES_STEP_SUCCESS)
			sais_platforms_with_tasks_pending(vhd);

		if (idle) {
			/*
			 * Idle tasks have no say in their event's state, it
			 * was decided by the real tasks.  But the end of a
			 * slice is when its builder starts to owe rest.
			 */
			if (state == SAIES_SUCCESS || state == SAIES_FAIL ||
			    state == SAIES_CANCELLED || state == SAIES_YIELDED)
				sais_idle_slice_ended(vhd, (sqlite3 *)e->pdb,
						      task_uuid);
			goto done;
		}

		/* whatever runs after it can go ahead, or never will */
		gate_release = state == SAIES_SUCCESS || state == SAIES_FAIL ||
			       state == SAIES_CANCELLED;

		/* this try ended, see what went wrong in it, see s-problems.c */
		if (state == SAIES_SUCCESS || state == SAIES_FAIL) {
			int run = -1;

			lws_snprintf(update, sizeof(update), "select max(run) "
				     "from tasks where uuid='%s'", esc2);
			if (sqlite3_exec((sqlite3 *)e->pdb, update,
					 sql3_get_integer_cb, &run, NULL) ==
								SQLITE_OK &&
			    run >= 0)
				sais_problems_queue(vhd, task_uuid, run, 0);
		}

		/*
		 * So, how many tasks for this event?
		 */

		if (sqlite3_exec((sqlite3 *)e->pdb, "select count(*) from (select max(run) from tasks where idle=0 group by uuid)",
				 sql3_get_integer_cb, &count, NULL) != SQLITE_OK) {
			lwsl_err("%s: %s: %s: fail\n", __func__, update,
				 sqlite3_errmsg(vhd->server.pdb));
			goto bail;
		}

		/*
		 * ... how many completed well?
		 */

		if (sqlite3_exec((sqlite3 *)e->pdb, "select count(*) from (select max(run) as mx, state from tasks where idle=0 group by uuid) where state == 3",
				 sql3_get_integer_cb, &count_good, NULL) != SQLITE_OK) {
			lwsl_err("%s: %s: %s: fail\n", __func__, update,
				 sqlite3_errmsg(vhd->server.pdb));
			goto bail;
		}

		/*
		 * ... how many failed?
		 */

		if (sqlite3_exec((sqlite3 *)e->pdb, "select count(*) from (select max(run) as mx, state from tasks where idle=0 group by uuid) where state == 4",
				 sql3_get_integer_cb, &count_bad, NULL) != SQLITE_OK) {
			lwsl_err("%s: %s: %s: fail\n", __func__, update,
				 sqlite3_errmsg(vhd->server.pdb));
			goto bail;
		}

		/*
		 * Decide how to set the event state based on that
		 */

		lwsl_notice("%s: ev %s, task %s, state %d -> %d, count %u, good %u, bad %u, oes %d\n",
			    __func__, event_uuid, task_uuid, task_ostate, state,
			    count, count_good, count_bad, (int)oes);

		sta = SAIES_BEING_BUILT;

		if (count) {
			if (count == count_good)
				sta = SAIES_SUCCESS;
			else
				if (count == count_bad)
					sta = SAIES_FAIL;
				else
					if (count_bad)
						sta = SAIES_BEING_BUILT_HAS_FAILURES;
		}

		if (oes == SAIES_DELETED)
			sta = SAIES_DELETED;

		if (sta != oes) {
			lwsl_notice("%s: event state changed\n", __func__);

			/*
			 * Update the event
			 */

			lws_sql_purify(esc1, event_uuid, sizeof(esc1));
			lws_snprintf(update, sizeof(update),
				"update events set state=%d where uuid='%s'", sta, esc1);

			if (sqlite3_exec(vhd->server.pdb, update, NULL, NULL, NULL) != SQLITE_OK) {
				lwsl_err("%s: %s: %s: fail\n", __func__, update,
					 sqlite3_errmsg(vhd->server.pdb));
				goto bail;
			}

			sais_eventchange(vhd->h_ss_websrv, event_uuid, (int)sta);
		}
	}

done:
	sai_event_db_close(&vhd->sqlite3_cache, (sqlite3 **)&e->pdb);
	lwsac_free(&ac);

	if (gate_cancelled && state != task_ostate)
		sais_task_logf(vhd, task_uuid, "Not run, since %s, which it "
			       "runs after, didn't succeed", after_name);

	if (gate_release)
		sais_task_gate_release(vhd, task_uuid);

	return 0;

bail:
	if (e)
		sai_event_db_close(&vhd->sqlite3_cache, (sqlite3 **)&e->pdb);
	lwsac_free(&ac);

	return 1;
}

int
sais_task_pause(struct vhd *vhd, const char *task_uuid)
{
	char event_uuid[33], esc_uuid[129], q[384];
	int build_step = -1, state = -1;
	sqlite3 *pdb = NULL;

	sai_task_uuid_to_event_uuid(event_uuid, task_uuid);
	if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
			      vhd->sqlite3_path_lhs, event_uuid, 0, &pdb)) {
		lwsl_err("%s: unable to open db for event %s\n", __func__, event_uuid);
		return -1;
	}

	lws_sql_purify(esc_uuid, task_uuid, sizeof(esc_uuid));
	lws_snprintf(q, sizeof(q),
		     "select build_step,state from tasks where uuid='%s' order by run desc limit 1",
		     esc_uuid);

	if (sqlite3_exec(pdb, q, sql3_get_integer_cb, &build_step,
			 NULL) != SQLITE_OK)
		build_step = -1;
	/* sql3_get_integer_cb will put the last column in there */
	if (sqlite3_exec(pdb, q, sql3_get_integer_cb, &state,
			 NULL) != SQLITE_OK)
		state = -1;

	if (state == SAIES_PASSED_TO_BUILDER || state == SAIES_BEING_BUILT) {
		/*
		 * If it's already building, we need to cancel it on the
		 * builder and decrement the step so it restarts this step
		 * on resume
		 */
		if (build_step > 0) {
			build_step--;
			lws_snprintf(q, sizeof(q),
				     "update tasks set build_step=%d where uuid='%s' and run=(select max(run) from tasks where uuid='%s')",
				     build_step, esc_uuid, esc_uuid);
			sqlite3_exec(pdb, q, NULL, NULL, NULL);
		}
		/*
		 * If it resumes past its first step, it needs the earlier
		 * steps' work in the builder's job dir
		 */
		sais_task_stop_on_builders(vhd, task_uuid,
				build_step > 0 ? SAIS_STOP_RESUME : 0);
	}

	sai_event_db_close(&vhd->sqlite3_cache, &pdb);

	return sais_set_task_state(vhd, task_uuid, SAIES_PAUSED, 0, 0);
}

int
sais_task_cancel(struct vhd *vhd, const char *task_uuid, int erase, int killed)
{
	sai_cancel_t *can;

	/*
	 * For every pss that we have from builders...
	 */
	lws_start_foreach_dll(struct lws_dll2 *, p, vhd->builders.head) {
		struct pss *pss = lws_container_of(p, struct pss, same);


		/*
		 * ... queue the task cancel message
		 */
		can = malloc(sizeof *can);
		if (!can)
			return -1;
		memset(can, 0, sizeof(*can));

		lws_strncpy(can->task_uuid, task_uuid, sizeof(can->task_uuid));
		can->erase = (unsigned int)erase;
		can->killed = (unsigned int)killed;

		lws_dll2_add_tail(&can->list, &pss->task_cancel_owner);

		lws_callback_on_writable(pss->wsi);

	} lws_end_foreach_dll(p);

	sais_taskchange(vhd->h_ss_websrv, task_uuid, SAIES_CANCELLED);

	/*
	 * Recompute startable task platforms and broadcast to all sai-power,
	 * after there has been a change in tasks
	 */
	sais_platforms_with_tasks_pending(vhd);

	return 0;
}

int
sais_task_stop_on_builders(struct vhd *vhd, const char *task_uuid,
			   unsigned int flags)
{
	char event_uuid[33], builder_name[128], esc_uuid[129], q[128];
	struct pss *pss_match = NULL;
	sqlite3 *pdb = NULL;
	sai_cancel_t *can;
	sai_plat_t *sp;

	lwsl_notice("%s: builders count %d\n", __func__, vhd->builders.count);

	/*
	 * We will send the task cancel message only to the builder that was
	 * assigned the task, if any.
	 */

	sai_task_uuid_to_event_uuid(event_uuid, task_uuid);

	if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
			      vhd->sqlite3_path_lhs, event_uuid, 0, &pdb)) {
		lwsl_err("%s: unable to open event-specific database\n", __func__);
		return -1;
	}

	builder_name[0] = '\0';
	lws_sql_purify(esc_uuid, task_uuid, sizeof(esc_uuid));
	lws_snprintf(q, sizeof(q), "select builder_name from tasks where uuid='%s' order by run desc limit 1",
		     esc_uuid);
	if (sqlite3_exec(pdb, q, sql3_get_string_cb, builder_name, NULL) !=
							SQLITE_OK ||
	    !builder_name[0]) {
		sai_event_db_close(&vhd->sqlite3_cache, &pdb);
		/*
		 * This is not an error... the task may not have had a builder
		 * assigned yet.  There's nothing to do.
		 */
		return 0;
	}
	sai_event_db_close(&vhd->sqlite3_cache, &pdb);

	/*
	 * This frees the sqlite task from being bound to any builder... unless
	 * it is going to carry on from where it is, which it can only do in
	 * this builder's job dir
	 */

	if (!(flags & SAIS_STOP_RESUME))
		sais_bind_task_to_builder(vhd, NULL, NULL, task_uuid);

	/*
	 * If this can't reach the builder, a step it has running carries on,
	 * so say why we didn't tell it
	 */

	sp = sais_builder_from_uuid(vhd, builder_name);
	if (!sp) {
		lwsl_notice("%s: %s: builder %s isn't known, can't stop it "
			    "there\n", __func__, task_uuid, builder_name);
		return 0;
	}

	lws_start_foreach_dll(struct lws_dll2 *, p, vhd->builders.head) {
		struct pss *pss = lws_container_of(p, struct pss, same);
		if (pss->wsi == sp->wsi) {
			pss_match = pss;
			break;
		}
	} lws_end_foreach_dll(p);

	if (!pss_match) {
		lwsl_warn("%s: %s: builder %s has no link (wsi %p), can't stop "
			  "it there\n", __func__, task_uuid, builder_name,
			  (void *)sp->wsi);
		return 0;
	}

	can = malloc(sizeof *can);
	if (!can)
		return -1;

	memset(can, 0, sizeof(*can));

	lws_strncpy(can->task_uuid, task_uuid, sizeof(can->task_uuid));
	can->erase = !!(flags & SAIS_STOP_ERASE);
	can->killed = !!(flags & SAIS_STOP_KILLED);
	can->resume = !!(flags & SAIS_STOP_RESUME);

	lws_dll2_add_tail(&can->list, &pss_match->task_cancel_owner);
	lws_callback_on_writable(pss_match->wsi);

	lwsl_notice("%s: %s: asked builder %s to stop it (erase %d, killed %d, "
		    "resume %d)\n", __func__, task_uuid, builder_name,
		    can->erase, can->killed, can->resume);

	return 0;
}

/*
 * Keep the task record itself, but remove all logs and artifacts related to
 * it and reset the task state back to WAITING.
 */

sai_db_result_t
sais_task_clear_build_and_logs(struct vhd *vhd, const char *task_uuid, int from_rejection)
{
	char esc[96], cmd[256], event_uuid[33];
	sqlite3 *pdb = NULL;
	int ret;

	lwsl_notice("%s: ================== task reset %s\n", __func__, task_uuid);

	if (!task_uuid[0])
		return SAI_DB_RESULT_OK;

	/* whatever step it was on isn't going to report */
	sais_planner_task_ended(vhd, task_uuid, 0);

	if (!from_rejection)
		/*
		 * logs we're holding for the last run must go there, not the
		 * new one
		 */
		sais_logcache_flush(vhd);

	sai_task_uuid_to_event_uuid(event_uuid, task_uuid);

	if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
			      vhd->sqlite3_path_lhs, event_uuid, 0, &pdb)) {
		lwsl_err("%s: unable to open event-specific database\n",
				__func__);

		return SAI_DB_RESULT_ERROR;
	}

	struct lwsac *ac = NULL;
	lws_dll2_owner_t o;

	lws_sql_purify(esc, task_uuid, sizeof(esc));
	lws_snprintf(cmd, sizeof(cmd), " and uuid='%s'", esc);
	
	ret = lws_struct_sq3_deserialize(pdb, cmd, "run desc", lsm_schema_sq3_map_task, &o, &ac, 0, 1);
	if (ret >= 0 && o.head) {
		sai_task_t *t = lws_container_of(o.head, sai_task_t, list);

		if (!from_rejection) {
			/*
			 * The run being replaced has ended, if it hadn't
			 * already: say so, rather than leave it looking like
			 * it's still going, and holding a job dir.  Its log
			 * just stops wherever it got to, and lost says if
			 * that was its builder disconnecting.
			 */
			lws_snprintf(cmd, sizeof(cmd),
				"update tasks set state=%d,occupied_until=0 "
				"where uuid='%s' and run=%d and state not in "
				"(%d,%d,%d,%d,%d)", SAIES_CANCELLED, esc, t->run,
				SAIES_SUCCESS, SAIES_FAIL, SAIES_CANCELLED,
				SAIES_DELETED, SAIES_YIELDED);
			if (sqlite3_exec(pdb, cmd, NULL, NULL, NULL) != SQLITE_OK)
				lwsl_err("%s: unable to end run %d of %s\n",
					 __func__, t->run, task_uuid);

			t->run++;
		}
			
		t->started = 0;
		t->started_us = 0;
		t->duration = 0;
		t->build_step = 0;
		
		if (!from_rejection) {
			/* the new run hasn't been lost to anything yet */
			t->lost = 0;
			/* ... nor does it have a job dir yet */
			t->occupied_until = 0;
			/* Reset builder bindings for the new run so it can be picked up by any suitable builder */
			t->builder[0] = '\0';
			t->builder_name[0] = '\0';
			t->server_name = "";
			t->state = -1;
			/* serialize as a new row */
			lws_struct_sq3_serialize(pdb, lsm_schema_sq3_map_task, &o, 0);
		} else {
			/* update the existing row if it's a rejection */
			lws_snprintf(cmd, sizeof(cmd), 
				"update tasks set state=%d,started=0,started_us=0,duration=0,build_step=0,occupied_until=0 where uuid='%s' and run=%d",
				-1, esc, t->run);
			sqlite3_exec(pdb, cmd, NULL, NULL, NULL);
		}
	}
	
	lwsac_free(&ac);
	sai_event_db_close(&vhd->sqlite3_cache, &pdb);

	sais_set_task_state(vhd, task_uuid, SAIES_WAITING, 0, 0);

	sais_task_stop_on_builders(vhd, task_uuid, 0);

	if (!from_rejection)
		/* what ran after its last run has to run after this one */
		sais_task_gate_reset_after(vhd, task_uuid, 0);

	/*
	 * Reassess now if there's a builder we can match to a pending task,
	 * but not if we are being reset due to a rejection... that would
	 * just cause us to spam the builder with the same task again
	 */

	if (!from_rejection) {
		lwsl_err("%s: scheduling sul_central to find a new task\n", __func__);
		lws_sul_schedule(vhd->context, 0, &vhd->sul_central, sais_central_cb, 1);
	}

	/*
	 * Recompute startable task platforms and broadcast to all sai-power,
	 * after there has been a change in tasks
	 */
	sais_platforms_with_tasks_pending(vhd);

	lwsl_notice("%s: exiting OK\n", __func__);

	return SAI_DB_RESULT_OK;
}

sai_db_result_t
sais_task_remove_all_tries(struct vhd *vhd, const char *task_uuid)
{
	char esc[96], cmd[384], event_uuid[33];
	sqlite3 *pdb = NULL;

	lwsl_notice("%s: ================== task remove all tries %s\n", __func__, task_uuid);

	if (!task_uuid[0])
		return SAI_DB_RESULT_OK;

	sai_task_uuid_to_event_uuid(event_uuid, task_uuid);

	if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
			      vhd->sqlite3_path_lhs, event_uuid, 0, &pdb)) {
		lwsl_err("%s: unable to open event-specific database\n",
				__func__);
		return SAI_DB_RESULT_ERROR;
	}

	lws_sql_purify(esc, task_uuid, sizeof(esc));

	sais_task_stop_on_builders(vhd, task_uuid, 0);

	lws_snprintf(cmd, sizeof(cmd), "DELETE FROM logs WHERE task_uuid='%s'", esc);
	sqlite3_exec(pdb, cmd, NULL, NULL, NULL);

	lws_snprintf(cmd, sizeof(cmd), "DELETE FROM artifacts WHERE task_uuid='%s'", esc);
	sqlite3_exec(pdb, cmd, NULL, NULL, NULL);

	sais_problems_forget_task(vhd, pdb, task_uuid);

	lws_snprintf(cmd, sizeof(cmd), "DELETE FROM tasks WHERE uuid='%s' AND run > 0", esc);
	sqlite3_exec(pdb, cmd, NULL, NULL, NULL);

	lws_snprintf(cmd, sizeof(cmd), 
		"update tasks set state=%d,started=0,started_us=0,duration=0,build_step=0,lost=0,occupied_until=0,builder_name='',builder='',server_name='' where uuid='%s' and run=0",
		-1, esc);
	sqlite3_exec(pdb, cmd, NULL, NULL, NULL);

	sai_event_db_close(&vhd->sqlite3_cache, &pdb);

	sais_set_task_state(vhd, task_uuid, SAIES_WAITING, 0, 0);

	/* and what ran after it starts again from scratch too */
	sais_task_gate_reset_after(vhd, task_uuid, 1);

	lwsl_notice("%s: scheduling sul_central to find a new task\n", __func__);
	lws_sul_schedule(vhd->context, 0, &vhd->sul_central, sais_central_cb, 1);

	sais_platforms_with_tasks_pending(vhd);

	return SAI_DB_RESULT_OK;
}

sai_db_result_t
sais_task_rebuild_last_step(struct vhd *vhd, const char *task_uuid)
{
	char esc[96], cmd[384], event_uuid[33];
	struct lwsac *ac = NULL;
	sqlite3 *pdb = NULL;
	lws_dll2_owner_t o;
	sai_task_t *task;
	int ret;

	if (!task_uuid[0])
		return SAI_DB_RESULT_OK;

	lwsl_notice("%s: received request to rebuild last step of task %s\n",
		    __func__, task_uuid);

	sais_planner_task_ended(vhd, task_uuid, 0);

	sai_task_uuid_to_event_uuid(event_uuid, task_uuid);

	if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
			      vhd->sqlite3_path_lhs, event_uuid, 0, &pdb)) {
		lwsl_err("%s: unable to open event-specific database\n",
				__func__);

		return SAI_DB_RESULT_ERROR;
	}

	lws_sql_purify(esc, task_uuid, sizeof(esc));
	lws_snprintf(cmd, sizeof(cmd), " and uuid='%s'", esc);
	ret = lws_struct_sq3_deserialize(pdb, cmd, NULL,
					 lsm_schema_sq3_map_task, &o, &ac, 0, 1);
	if (ret < 0 || !o.head) {
		sai_event_db_close(&vhd->sqlite3_cache, &pdb);
		lwsac_free(&ac);
		return SAI_DB_RESULT_ERROR;
	}

	task = lws_container_of(o.head, sai_task_t, list);

	int new_step = task->build_step > 0 ? task->build_step - 1 : 0;

	lws_snprintf(cmd, sizeof(cmd),
		     "update tasks set build_step=%d%s where uuid='%s' and run=(select max(run) from tasks where uuid='%s')",
		     new_step, new_step == 0 ?
				",builder_name='',builder='',occupied_until=0" : "",
		     esc, esc);

	ret = sqlite3_exec(pdb, cmd, NULL, NULL, NULL);
	if (ret != SQLITE_OK) {
		sai_event_db_close(&vhd->sqlite3_cache, &pdb);
		lwsac_free(&ac);
		if (ret == SQLITE_BUSY)
			return SAI_DB_RESULT_BUSY;

		lwsl_err("%s: %s: %s: fail\n", __func__, cmd,
			 sqlite3_errmsg(pdb));
		return SAI_DB_RESULT_ERROR;
	}

	lwsac_free(&ac);
	sai_event_db_close(&vhd->sqlite3_cache, &pdb);

	sais_set_task_state(vhd, task_uuid, SAIES_WAITING, 0, 0);

	/* past the first step, it goes on in the builder's job dir */
	sais_task_stop_on_builders(vhd, task_uuid,
				   new_step > 0 ? SAIS_STOP_RESUME : 0);

	/*
	 * What ran after it, or was cancelled since it failed, has to run
	 * after however it comes out this time
	 */
	sais_task_gate_reset_after(vhd, task_uuid, 0);

	lwsl_err("%s: scheduling sul_central to find a new task\n", __func__);
	lws_sul_schedule(vhd->context, 0, &vhd->sul_central, sais_central_cb, 1);

	sais_platforms_with_tasks_pending(vhd);

	lwsl_notice("%s: exiting OK\n", __func__);

	return SAI_DB_RESULT_OK;
}
