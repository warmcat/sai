/*
 * Sai server - ./src/server/s-gate.c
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
 * Gated tasks: a .sai.json configuration can run "after" another, eg, tests
 * on windows of what a linux task cross-built for it.  Its tasks are created
 * with the event like any other, but SAIES_GATED, and only go on to WAITING,
 * to be offered to builders, once the task they run after has succeeded.
 * Their builder fetches that task's artifacts before their build steps
 * start, see s-inputs.c.
 *
 * The task a gated task runs after is the event's one task of the
 * configuration it names.  That's only known once the event has all its
 * tasks, since the configurations can come in any order, see
 * sais_task_gates_resolve().
 *
 * The gate itself is applied in sais_set_task_state(): whatever asks for a
 * gated task to wait, eg, a retry, a resume or a builder handing it back, it
 * only waits once the task it runs after has succeeded.
 */

#include <libwebsockets.h>
#include <string.h>

#include "s-private.h"

typedef struct sais_gate_task {
	lws_dll2_t		list;
	char			uuid[65];
	char			after_uuid[65]; /* only for resolving */
} sais_gate_task_t;

static const char *
sais_gate_col(sqlite3_stmt *sm, int col)
{
	const char *s = (const char *)sqlite3_column_text(sm, col);

	return s ? s : "";
}

/*
 * The state a task asked to go to WAITING goes to instead, for its gate:
 * WAITING if it has none or the task it runs after succeeded, CANCELLED if
 * that task didn't, else GATED.  after_name is set to what it runs after.
 */

sai_event_state_t
sais_task_gate_state(sqlite3 *pdb, const char *task_uuid, char *after_name,
		     size_t after_name_len)
{
	char after_uuid[65];
	sqlite3_stmt *sm;
	int pstate = -1;

	after_name[0] = after_uuid[0] = '\0';

	if (sqlite3_prepare_v2(pdb, "SELECT ifnull(after_name,''), "
			       "ifnull(after_uuid,'') FROM tasks WHERE "
			       "uuid = ? ORDER BY run DESC LIMIT 1", -1, &sm,
			       NULL) != SQLITE_OK) {
		lwsl_err("%s: %s\n", __func__, sqlite3_errmsg(pdb));
		return SAIES_WAITING;
	}
	sqlite3_bind_text(sm, 1, task_uuid, -1, SQLITE_STATIC);
	if (sqlite3_step(sm) == SQLITE_ROW) {
		lws_strncpy(after_name, sais_gate_col(sm, 0), after_name_len);
		lws_strncpy(after_uuid, sais_gate_col(sm, 1),
			    sizeof(after_uuid));
	}
	sqlite3_finalize(sm);

	if (!after_name[0])
		return SAIES_WAITING;

	if (!after_uuid[0])
		/* we don't know which task it's after yet */
		return SAIES_GATED;

	if (sqlite3_prepare_v2(pdb, "SELECT state FROM tasks WHERE uuid = ? "
			       "ORDER BY run DESC LIMIT 1", -1, &sm,
			       NULL) != SQLITE_OK) {
		lwsl_err("%s: %s\n", __func__, sqlite3_errmsg(pdb));
		return SAIES_GATED;
	}
	sqlite3_bind_text(sm, 1, after_uuid, -1, SQLITE_STATIC);
	if (sqlite3_step(sm) == SQLITE_ROW)
		pstate = sqlite3_column_int(sm, 0);
	sqlite3_finalize(sm);

	switch (pstate) {
	case SAIES_SUCCESS:
		return SAIES_WAITING;
	case -1: /* it's gone */
	case SAIES_FAIL:
	case SAIES_CANCELLED:
	case SAIES_DELETED:
		return SAIES_CANCELLED;
	}

	return SAIES_GATED;
}

/*
 * The tasks that run after task_uuid, whose latest run is gated, or with
 * !gated, isn't
 */

static int
sais_gate_list_after(sqlite3 *pdb, const char *task_uuid, int gated,
		     struct lwsac **ac, lws_dll2_owner_t *o)
{
	sais_gate_task_t *gt;
	sqlite3_stmt *sm;

	lws_dll2_owner_clear(o);

	if (sqlite3_prepare_v2(pdb, "SELECT uuid, state FROM tasks t1 WHERE "
			       "after_uuid = ? AND run = (SELECT max(run) "
			       "FROM tasks t2 WHERE t2.uuid = t1.uuid)", -1,
			       &sm, NULL) != SQLITE_OK) {
		lwsl_err("%s: %s\n", __func__, sqlite3_errmsg(pdb));
		return -1;
	}
	sqlite3_bind_text(sm, 1, task_uuid, -1, SQLITE_STATIC);

	while (sqlite3_step(sm) == SQLITE_ROW) {
		if ((sqlite3_column_int(sm, 1) == SAIES_GATED) != !!gated)
			continue;

		gt = lwsac_use_zero(ac, sizeof(*gt), 1024);
		if (!gt) {
			sqlite3_finalize(sm);
			return -1;
		}
		lws_strncpy(gt->uuid, sais_gate_col(sm, 0), sizeof(gt->uuid));
		lws_dll2_add_tail(&gt->list, o);
	}
	sqlite3_finalize(sm);

	return 0;
}

/*
 * task_uuid's run just ended: the tasks gated on it go on to WAITING if it
 * succeeded, or are cancelled if it didn't, by sais_set_task_state() applying
 * their gate
 */

void
sais_task_gate_release(struct vhd *vhd, const char *task_uuid)
{
	char event_uuid[33];
	struct lwsac *ac = NULL;
	sqlite3 *pdb = NULL;
	lws_dll2_owner_t o;
	int n;

	sai_task_uuid_to_event_uuid(event_uuid, task_uuid);
	if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
				     vhd->sqlite3_path_lhs, event_uuid, 0,
				     &pdb))
		return;

	n = sais_gate_list_after(pdb, task_uuid, 1, &ac, &o);
	sai_event_db_close(&vhd->sqlite3_cache, &pdb);

	if (!n)
		lws_start_foreach_dll(struct lws_dll2 *, d, o.head) {
			sais_gate_task_t *gt = lws_container_of(d,
						sais_gate_task_t, list);

			sais_set_task_state(vhd, gt->uuid, SAIES_WAITING, 0, 0);

		} lws_end_foreach_dll(d);

	lwsac_free(&ac);
}

/*
 * task_uuid is starting a new run, or starting again from scratch with
 * fresh: whatever ran after its last run, or was cancelled since that failed,
 * has to run again after the new one.  Tasks still gated on it just carry on
 * waiting for it.
 */

void
sais_task_gate_reset_after(struct vhd *vhd, const char *task_uuid, int fresh)
{
	char event_uuid[33];
	struct lwsac *ac = NULL;
	sqlite3 *pdb = NULL;
	lws_dll2_owner_t o;
	int n;

	sai_task_uuid_to_event_uuid(event_uuid, task_uuid);
	if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
				     vhd->sqlite3_path_lhs, event_uuid, 0,
				     &pdb))
		return;

	n = sais_gate_list_after(pdb, task_uuid, 0, &ac, &o);
	sai_event_db_close(&vhd->sqlite3_cache, &pdb);

	if (!n)
		lws_start_foreach_dll(struct lws_dll2 *, d, o.head) {
			sais_gate_task_t *gt = lws_container_of(d,
						sais_gate_task_t, list);

			lwsl_notice("%s: %s runs after %s, which starts "
				    "again\n", __func__, gt->uuid, task_uuid);

			if (fresh)
				sais_task_remove_all_tries(vhd, gt->uuid);
			else
				sais_task_clear_build_and_logs(vhd, gt->uuid,
							       0);

		} lws_end_foreach_dll(d);

	lwsac_free(&ac);
}

/*
 * The event's tasks are all in: find the task each gated task in it runs
 * after, that it doesn't know yet.  It's the event's task of the
 * configuration it names, which mustn't itself run after anything, on one
 * platform only, since it has to be clear whose artifacts are wanted; an idle
 * lane of it doesn't count.  If it's on more than one platform, or the event
 * doesn't have it, eg, it's restricted to some other branch, the gated task
 * can never run, and it's removed.
 *
 * Returns how many gated tasks were removed, or -1 for trouble.
 */

int
sais_task_gates_resolve(struct vhd *vhd, const char *event_uuid)
{
	char producer[65], plat[96];
	sqlite3_stmt *sm, *sm1;
	struct lwsac *ac = NULL;
	sqlite3 *pdb = NULL;
	lws_dll2_owner_t o, ok;
	sais_gate_task_t *gt;
	int removed = 0, many;

	lws_dll2_owner_clear(&o);
	lws_dll2_owner_clear(&ok);

	if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
				     vhd->sqlite3_path_lhs, event_uuid, 0,
				     &pdb))
		return -1;

	if (sqlite3_prepare_v2(pdb, "SELECT uuid, after_name, taskname, "
			       "platform FROM tasks WHERE "
			       "ifnull(after_name,'') != '' AND "
			       "ifnull(after_uuid,'') = '' GROUP BY uuid", -1,
			       &sm, NULL) != SQLITE_OK)
		goto bail;

	if (sqlite3_prepare_v2(pdb, "SELECT uuid, platform FROM tasks t1 "
			       "WHERE taskname = ? AND ifnull(idle,0) = 0 AND "
			       "ifnull(after_name,'') = '' AND run = (SELECT "
			       "max(run) FROM tasks t2 WHERE t2.uuid = "
			       "t1.uuid) ORDER BY rowid DESC", -1, &sm1,
			       NULL) != SQLITE_OK) {
		sqlite3_finalize(sm);
		goto bail;
	}

	while (sqlite3_step(sm) == SQLITE_ROW) {
		const char *uuid = sais_gate_col(sm, 0),
			   *after = sais_gate_col(sm, 1);

		producer[0] = '\0';
		many = 0;

		sqlite3_reset(sm1);
		sqlite3_bind_text(sm1, 1, after, -1, SQLITE_TRANSIENT);
		while (sqlite3_step(sm1) == SQLITE_ROW) {
			if (!producer[0]) {
				lws_strncpy(producer, sais_gate_col(sm1, 0),
					    sizeof(producer));
				lws_strncpy(plat, sais_gate_col(sm1, 1),
					    sizeof(plat));
				continue;
			}
			if (strcmp(plat, sais_gate_col(sm1, 1)))
				many = 1;
		}

		gt = lwsac_use_zero(&ac, sizeof(*gt), 1024);
		if (!gt)
			break;
		lws_strncpy(gt->uuid, uuid, sizeof(gt->uuid));

		if (!producer[0] || many) {
			lwsl_notice("%s: %s (%s on %s) runs after %s, which "
				    "%s, removing it\n", __func__, uuid,
				    sais_gate_col(sm, 2), sais_gate_col(sm, 3),
				    after, many ? "is on more than one "
				    "platform" : "isn't in the event, or runs "
				    "after something itself");
			lws_dll2_add_tail(&gt->list, &o);
			continue;
		}

		lws_strncpy(gt->after_uuid, producer, sizeof(gt->after_uuid));
		lws_dll2_add_tail(&gt->list, &ok);
	}

	sqlite3_finalize(sm1);
	sqlite3_finalize(sm);

	/*
	 * Change the tasks table only now we're not reading it.  The uuids
	 * are all from the db, but they go in the SQL, so make sure.
	 */

	lws_start_foreach_dll(struct lws_dll2 *, d, ok.head) {
		char q[192];

		gt = lws_container_of(d, sais_gate_task_t, list);
		if (sais_validate_id(gt->uuid, SAI_TASKID_LEN) ||
		    sais_validate_id(gt->after_uuid, SAI_TASKID_LEN))
			continue;
		lws_snprintf(q, sizeof(q), "UPDATE tasks SET after_uuid='%s' "
			     "WHERE uuid='%s'", gt->after_uuid, gt->uuid);
		sai_sqlite3_statement(pdb, q, "gate resolve");
	} lws_end_foreach_dll(d);

	lws_start_foreach_dll(struct lws_dll2 *, d, o.head) {
		char q[128];

		gt = lws_container_of(d, sais_gate_task_t, list);
		if (sais_validate_id(gt->uuid, SAI_TASKID_LEN))
			continue;
		lws_snprintf(q, sizeof(q), "DELETE FROM tasks WHERE uuid='%s'",
			     gt->uuid);
		sai_sqlite3_statement(pdb, q, "remove ungateable task");
		removed++;
	} lws_end_foreach_dll(d);

	sai_event_db_close(&vhd->sqlite3_cache, &pdb);

	/*
	 * Usually what they run after has only just been created too, and
	 * they stay gated.  But a casual task can be added after the task it
	 * runs after already ran.
	 */

	lws_start_foreach_dll(struct lws_dll2 *, d, ok.head) {
		gt = lws_container_of(d, sais_gate_task_t, list);
		sais_set_task_state(vhd, gt->uuid, SAIES_WAITING, 0, 0);
	} lws_end_foreach_dll(d);

	lwsac_free(&ac);

	return removed;

bail:
	lwsl_err("%s: %s\n", __func__, sqlite3_errmsg(pdb));
	sai_event_db_close(&vhd->sqlite3_cache, &pdb);

	return -1;
}
