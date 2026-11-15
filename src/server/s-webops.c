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
 *
 */

#include <libwebsockets.h>
#include <string.h>
#include <time.h>
#include <assert.h>

#include "s-private.h"


/*
 * This is the only path to send things from server -> web
 *
 * It will copy the incoming buffer fragment into a buflist in order.  So you
 * should dump all your fragments for a message in here one after the other
 * and the message will go out uninterrupted.  Having this as the only tx path
 * allows us to guarantee we won't interrupt the fragment sequencing.
 *
 * The fragment sizing does not have to be related to ss usage sizing, it can
 * be larger and it will be used from the buflist according to what SS wants.
 *
 *
 * This is a bit tricky because the per sai-web buflist may be in the middle of
 * a series of fragments for an existing message.  We can't snipe our way in
 * the middle and start dumping logs then.  And, each sai-web connection may
 * be in a different situation for ongoing existing messages.
 *
 * To solve this, we use lws_wsmsg_ apis to reassemble the various sources
 * of messages using private buflists before emptying them into the upstream
 * buflist.
 */

static void
_sais_websrv_broadcast(struct lws_ss_handle *h, void *arg)
{
	websrvss_srv_t *m	   = (websrvss_srv_t *)lws_ss_to_user_object(h);
	lws_wsmsg_info_t *info_in  = (lws_wsmsg_info_t *)arg;
	lws_wsmsg_info_t info	   = *info_in;
	unsigned int *pi	   = (unsigned int *)((const char *)info.buf - sizeof(int));

	info.upstream			= &m->bl_srv_to_web;
	info.private_owners		= m->private_owners;

	/*
	 * sai-web might not be taking it... then it has fallen too far behind
	 * to catch up, so drop the connection: it gets everything afresh when
	 * it reconnects.  Say so once, not for each message that follows
	 * while the connection goes.
	 */

	if (lws_buflist2_total_len(&m->bl_srv_to_web) + sizeof(int) +
					info.len > SAIS_WEBSRV_BACKLOG_MAX) {
		if (!m->backlog_warned) {
			lwsl_ss_warn(h, "server->web backlog reached %uKiB in "
				     "%u msgs, dropping the connection",
				     (unsigned int)(lws_buflist2_total_len(
					     &m->bl_srv_to_web) / 1024),
				     (unsigned int)lws_dll2_count(
					     &m->bl_srv_to_web.owner));
			m->backlog_warned = 1;
			lws_ss_start_timeout(h, 1);
		}

		return;
	}

	*pi = info.ss_flags;

	info.buf	= info.buf - sizeof(int);
	info.len	= info.len + sizeof(int);

	if (lws_wsmsg_append(&info) < 0)
		lwsl_ss_err(h, "failed to append"); /* still ask to drain */

	if (lws_ss_request_tx(h))
		lwsl_ss_err(h, "failed to request tx");
}

int
sais_websrv_broadcast_REQUIRES_LWS_PRE(struct lws_ss_handle *hsrv,
				       lws_wsmsg_info_t *info)
{
	/* calls back for every connected client on server */
	lws_ss_server_foreach_client(hsrv, _sais_websrv_broadcast, info);

	return 0;
}


/*
 * We will copy the buflist bl on to every sai-web client connected to our
 * sai-server server, then empty bl.
 */

void
sais_websrv_broadcast_buflist(struct lws_ss_handle *hsrv, struct lws_buflist **bl)
{
	size_t total = 0, max_len;
	uint8_t *flat;
	lws_wsmsg_info_t info;

	if (!bl || !*bl)
		return;

	max_len = lws_buflist_total_len(bl);
	if (!max_len) {
		lws_buflist_destroy_all_segments(bl);
		return;
	}

	/*
	 * We flatten it into a single contiguous buffer so we can broadcast
	 * it as a single SOM | EOM message, which prevents other messages
	 * getting interleaved in the middle of it in the upstream buflist.
	 */

	flat = malloc(LWS_PRE + sizeof(int) + max_len);
	if (!flat) {
		lwsl_err("%s: OOM\n", __func__);
		lws_buflist_destroy_all_segments(bl);
		return;
	}

	while (*bl) {
		uint8_t *frag;
		size_t flen = lws_buflist_next_segment_len(bl, &frag);

		if (flen > sizeof(int)) {
			memcpy(flat + LWS_PRE + sizeof(int) + total,
			       frag + sizeof(int), flen - sizeof(int));
			total += flen - sizeof(int);
		}
		lws_buflist_use_segment(bl, flen);
	}

	if (!total) {
		free(flat);
		return;
	}

	memset(&info, 0, sizeof(info));
	info.private_source_idx = SAI_WEBSRV_PB__PROXIED_FROM_BUILDER_LR;
	info.buf = flat + LWS_PRE + sizeof(int);
	info.len = total;
	info.ss_flags = LWSSS_FLAG_SOM | LWSSS_FLAG_EOM;

	lws_ss_server_foreach_client(hsrv, _sais_websrv_broadcast, &info);

	free(flat);
}


void
sais_taskchange(struct lws_ss_handle *hsrv, const char *task_uuid, int state)
{
	char tc[LWS_PRE + 256], *start = tc + LWS_PRE, esc[256];
	lws_wsmsg_info_t info;
	int n;

	lwsl_ss_info(hsrv, "sai-taskchange %s -> %d", task_uuid, state);

	n = lws_snprintf(start, sizeof(tc) - LWS_PRE,
			 "{\"schema\":\"sai-taskchange\", "
			 "\"event_hash\":\"%s\", \"state\":%d}",
			 lws_json_purify(esc, task_uuid, sizeof(esc) - 1, NULL),
			 state);

	memset(&info, 0, sizeof(info));
	info.private_source_idx		= SAI_WEBSRV_PB__GENERATED;
	info.buf			= (uint8_t *)start;
	info.len			= (size_t)n;
	info.ss_flags			= LWSSS_FLAG_SOM | LWSSS_FLAG_EOM;

	if (sais_websrv_broadcast_REQUIRES_LWS_PRE(hsrv, &info) < 0) {
		lwsl_warn("%s: buflist append failed\n", __func__);

		return;
	}
}

void
sais_eventchange(struct lws_ss_handle *hsrv, const char *event_uuid, int state)
{
	char tc[LWS_PRE + 256], *start = tc + LWS_PRE, esc[256];
	lws_wsmsg_info_t info;
	int n;

	lwsl_ss_notice(hsrv, "%%%%%%%% sai-eventchange %s -> %d", event_uuid, state);

	n = lws_snprintf(start, sizeof(tc) - LWS_PRE,
			 "{\"schema\":\"sai-eventchange\", "
			 "\"event_hash\":\"%s\", \"state\":%d}",
			 lws_json_purify(esc, event_uuid, sizeof(esc) - 1, NULL),
			 state);

	memset(&info, 0, sizeof(info));
	info.private_source_idx		= SAI_WEBSRV_PB__GENERATED;
	info.buf			= (uint8_t *)start;
	info.len			= (size_t)n;
	info.ss_flags			= LWSSS_FLAG_SOM | LWSSS_FLAG_EOM;

	if (sais_websrv_broadcast_REQUIRES_LWS_PRE(hsrv, &info) < 0) {
		lwsl_warn("%s: buflist append failed\n", __func__);

		return;
	}
}

/*
 * Remember the hash most recently pushed for (repo, ref), and the .sai.json
 * that came with it, if any.  Updated for every authenticated hook
 * notification, including scratch refs we don't CI, so an ad-hoc build can be
 * pointed at "the head of this branch as last pushed", and casual tasks can be
 * elaborated from its tree.
 *
 * The saifile is whatever the pusher put in their tree: it's only stored
 * here, it's parsed like any other before anything is made from it.
 *
 * untrusted says the push came with an untrusted key: whatever is made from
 * it is untrusted too, see sais_push_lookup().
 */
int
sais_push_record(struct vhd *vhd, const char *repo_name, const char *ref,
		 const char *hash, const char *saifile, size_t saifile_len,
		 int untrusted)
{
	sqlite3_stmt *stmt = NULL;
	int rc;

	if (sqlite3_prepare_v2(vhd->server.pdb,
			"INSERT OR REPLACE INTO pushes "
			"(repo_name, ref, hash, created, saifile, untrusted) "
			"VALUES (?, ?, ?, ?, ?, ?)",
			-1, &stmt, NULL) != SQLITE_OK) {
		lwsl_err("%s: prepare failed: %s\n", __func__,
			 sqlite3_errmsg(vhd->server.pdb));
		return 1;
	}

	sqlite3_bind_text(stmt, 1, repo_name, -1, SQLITE_STATIC);
	sqlite3_bind_text(stmt, 2, ref, -1, SQLITE_STATIC);
	sqlite3_bind_text(stmt, 3, hash, -1, SQLITE_STATIC);
	sqlite3_bind_int64(stmt, 4, (sqlite3_int64)lws_now_secs());
	if (saifile && saifile_len)
		sqlite3_bind_blob(stmt, 5, saifile, (int)saifile_len,
				  SQLITE_STATIC);
	else
		sqlite3_bind_null(stmt, 5);
	sqlite3_bind_int(stmt, 6, untrusted ? 1 : 0);

	rc = sqlite3_step(stmt);
	sqlite3_finalize(stmt);

	if (rc != SQLITE_DONE) {
		lwsl_err("%s: insert failed: %s\n", __func__,
			 sqlite3_errmsg(vhd->server.pdb));
		return 1;
	}

	return 0;
}

/*
 * Resolve (repo, ref) to the hash we should build for it: the most recent
 * push we were notified about, or failing that (eg, an event predating the
 * pushes table) the newest non-deleted event on that ref.
 *
 * *untrusted is set if that push or event was untrusted: anybody with an
 * untrusted key can push any hash to any ref, as far as we know, so what's
 * built from it has to be untrusted too.
 */
int
sais_push_lookup(struct vhd *vhd, const char *repo_name, const char *ref,
		 char *hash, size_t hash_len, int *untrusted)
{
	static const char * const q[] = {
		"SELECT hash, ifnull(untrusted,0) FROM pushes "
		"WHERE repo_name = ? AND ref = ?",
		"SELECT hash, ifnull(untrusted,0) FROM events "
		"WHERE repo_name = ? AND ref = ? "
		"AND state != 7 ORDER BY created DESC LIMIT 1"
	};
	sqlite3_stmt *stmt = NULL;
	int n, ret = 1;

	for (n = 0; n < (int)LWS_ARRAY_SIZE(q) && ret; n++) {
		if (sqlite3_prepare_v2(vhd->server.pdb, q[n], -1, &stmt,
				       NULL) != SQLITE_OK) {
			lwsl_err("%s: prepare %d failed: %s\n", __func__, n,
				 sqlite3_errmsg(vhd->server.pdb));
			continue;
		}

		sqlite3_bind_text(stmt, 1, repo_name, -1, SQLITE_STATIC);
		sqlite3_bind_text(stmt, 2, ref, -1, SQLITE_STATIC);

		if (sqlite3_step(stmt) == SQLITE_ROW) {
			const char *h = (const char *)sqlite3_column_text(stmt, 0);

			if (h && sai_is_git_hash(h)) {
				lws_strncpy(hash, h, hash_len);
				*untrusted = !!sqlite3_column_int(stmt, 1);
				ret = 0;
			}
		}

		sqlite3_finalize(stmt);
	}

	return ret;
}

/*
 * Is the event untrusted?  If we can't tell, it is.  uuid may be the event's,
 * or one of its tasks', which begin with the event's.
 */
int
sais_event_untrusted(struct vhd *vhd, const char *uuid)
{
	char event_uuid[SAI_EVENTID_LEN + 1];
	sqlite3_stmt *stmt = NULL;
	int r = 1;

	lws_strnncpy(event_uuid, uuid, SAI_EVENTID_LEN, sizeof(event_uuid));

	if (sqlite3_prepare_v2(vhd->server.pdb, "SELECT ifnull(untrusted,0) "
			       "FROM events WHERE uuid = ?", -1, &stmt,
			       NULL) != SQLITE_OK) {
		lwsl_err("%s: prepare failed: %s\n", __func__,
			 sqlite3_errmsg(vhd->server.pdb));
		return 1;
	}

	sqlite3_bind_text(stmt, 1, event_uuid, -1, SQLITE_STATIC);

	if (sqlite3_step(stmt) == SQLITE_ROW)
		r = !!sqlite3_column_int(stmt, 0);

	sqlite3_finalize(stmt);

	return r;
}

/*
 * Create a new ad-hoc event holding a single task, seeded from an existing
 * task.
 *
 * The seed's event supplies the repo and its urls; the seed task supplies the
 * platform, build dimension name (taskname), packages, artifacts and log
 * limit, so the result looks like any other task of that dimension in the UI.
 * The caller supplies the ref to build, which is resolved here to the hash
 * last pushed for it, and the build script, which may have been edited.
 *
 * Everything else about the new task (uuids, nonces, state) is freshly
 * minted; it is not a "run" of the seed and does not touch the seed's event.
 *
 * It's untrusted if the seed's event was, since its repo urls come from that,
 * or if the push it builds was.
 */
sai_db_result_t
sais_event_clone_task(struct vhd *vhd, const sai_browse_rx_taskclone_t *tc)
{
	sai_db_result_t r = SAI_DB_RESULT_ERROR;
	struct lwsac *ac_ev = NULL, *ac_task = NULL;
	char seed_event_uuid[33], esc[96], filt[160];
	lws_dll2_owner_t o_ev, o_task, owner;
	sai_event_t *seed_e, ev;
	sai_task_t *seed_t, *t = NULL;
	sqlite3 *pdb = NULL;
	char *err = NULL;
	int n, pu = 1;

	if (sais_validate_id(tc->seed_uuid, SAI_TASKID_LEN)) {
		lwsl_notice("%s: bad seed uuid\n", __func__);
		return SAI_DB_RESULT_ERROR;
	}

	/*
	 * The ref is exported into the builder's git helper script; it has
	 * to be a full, safe refname.  strlen() == sizeof - 1 means lws_struct
	 * truncated it on the way in, so it can't be what the user meant.
	 */
	if (strncmp(tc->ref, "refs/", 5) || !sai_is_safe_ref(tc->ref) ||
	    strlen(tc->ref) >= sizeof(tc->ref) - 1) {
		lwsl_notice("%s: rejecting ref '%s'\n", __func__, tc->ref);
		return SAI_DB_RESULT_ERROR;
	}

	if (!tc->build[0] || strlen(tc->build) >= sizeof(tc->build) - 1) {
		lwsl_notice("%s: rejecting empty or overlong build\n", __func__);
		return SAI_DB_RESULT_ERROR;
	}

	sai_task_uuid_to_event_uuid(seed_event_uuid, tc->seed_uuid);

	/* the seed's event, from the main events db */

	lws_sql_purify(esc, seed_event_uuid, sizeof(esc));
	lws_snprintf(filt, sizeof(filt), " and uuid='%s'", esc);
	n = lws_struct_sq3_deserialize(vhd->server.pdb, filt, NULL,
				       lsm_schema_sq3_map_event, &o_ev,
				       &ac_ev, 0, 1);
	if (n < 0 || !o_ev.head) {
		lwsl_notice("%s: no seed event %s\n", __func__, seed_event_uuid);
		goto bail;
	}
	seed_e = lws_container_of(o_ev.head, sai_event_t, list);

	/* the seed task, latest run, from its event-specific db */

	if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
				     vhd->sqlite3_path_lhs, seed_event_uuid,
				     0, &pdb)) {
		lwsl_notice("%s: unable to open seed event db\n", __func__);
		goto bail;
	}

	lws_sql_purify(esc, tc->seed_uuid, sizeof(esc));
	lws_snprintf(filt, sizeof(filt), " and uuid='%s'", esc);
	n = lws_struct_sq3_deserialize(pdb, filt, "run desc",
				       lsm_schema_sq3_map_task, &o_task,
				       &ac_task, 0, 1);
	sai_event_db_close(&vhd->sqlite3_cache, &pdb);
	if (n < 0 || !o_task.head) {
		lwsl_notice("%s: no seed task %s\n", __func__, tc->seed_uuid);
		goto bail;
	}
	seed_t = lws_container_of(o_task.head, sai_task_t, list);

	/* the new event: the seed's repo, but the requested ref's head */

	memset(&ev, 0, sizeof(ev));
	lws_strncpy(ev.repo_name, seed_e->repo_name, sizeof(ev.repo_name));
	lws_strncpy(ev.repo_fetchurl, seed_e->repo_fetchurl,
		    sizeof(ev.repo_fetchurl));
	lws_strncpy(ev.repo_weburl, seed_e->repo_weburl,
		    sizeof(ev.repo_weburl));
	lws_strncpy(ev.ref, tc->ref, sizeof(ev.ref));
	ev.sec = seed_e->sec;
	ev.adhoc = SAI_ADHOC_CLONE;

	if (sais_push_lookup(vhd, ev.repo_name, ev.ref, ev.hash,
			     sizeof(ev.hash), &pu)) {
		lwsl_notice("%s: no known push of %s for %s\n", __func__,
			    ev.ref, ev.repo_name);
		goto bail;
	}
	ev.untrusted = seed_e->untrusted || pu;

	sai_uuid16_create(vhd->context, ev.uuid);
	ev.created = (unsigned long long)lws_now_secs();
	ev.state = SAIES_WAITING;

	lws_dll2_clear(&ev.list);
	lws_dll2_owner_clear(&owner);
	lws_dll2_add_head(&ev.list, &owner);

	if (lws_struct_sq3_serialize(vhd->server.pdb, lsm_schema_sq3_map_event,
				     &owner, 0) < 0) {
		lwsl_err("%s: unable to create event\n", __func__);
		goto bail;
	}

	/* the single task, in the new event's own db */

	t = malloc(sizeof(*t));
	if (!t)
		goto bail;
	memset(t, 0, sizeof(*t));

	lws_strncpy(t->platform, seed_t->platform, sizeof(t->platform));
	lws_strncpy(t->taskname, seed_t->taskname, sizeof(t->taskname));
	lws_strncpy(t->packages, seed_t->packages, sizeof(t->packages));
	lws_strncpy(t->artifacts, seed_t->artifacts, sizeof(t->artifacts));
	lws_strncpy(t->build, tc->build, sizeof(t->build));
	t->task_log_limit = seed_t->task_log_limit;
	t->state = SAIES_WAITING;

	if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
				     vhd->sqlite3_path_lhs, ev.uuid, 1, &pdb)) {
		lwsl_err("%s: unable to create event db\n", __func__);
		goto bail;
	}

	sqlite3_exec(pdb, "BEGIN TRANSACTION", NULL, NULL, &err);
	if (err)
		sqlite3_free(err);

	n = sais_task_insert(vhd->context, pdb, &ev, t, 0);

	err = NULL;
	sqlite3_exec(pdb, "END TRANSACTION", NULL, NULL, &err);
	if (err)
		sqlite3_free(err);
	sai_event_db_close(&vhd->sqlite3_cache, &pdb);

	if (n < 0) {
		lwsl_err("%s: unable to create task\n", __func__);
		goto bail;
	}

	lwsl_notice("%s: ad-hoc event %s: %s %s on %s from %s\n", __func__,
		    ev.uuid, ev.repo_name, ev.ref, t->platform, tc->seed_uuid);

	/*
	 * Let sai-power / builders know there's something new, and let the
	 * sai-web instances (and so browsers) see the new event appear
	 */
	sais_platforms_with_tasks_pending(vhd);
	lws_sul_schedule(vhd->context, 0, &vhd->sul_central, sais_central_cb,
			 1 * LWS_US_PER_SEC);
	sais_eventchange(vhd->h_ss_websrv, ev.uuid, SAIES_WAITING);

	r = SAI_DB_RESULT_OK;

bail:
	free(t);
	lwsac_free(&ac_task);
	lwsac_free(&ac_ev);

	return r;
}

/*
 * Tell the sai-webs how a casual task request went.  Only the browser that
 * sent the request's nonce is told, by its sai-web.
 */
void
sais_casualresult(struct lws_ss_handle *hsrv, const sai_casualresult_t *res)
{
	char buf[LWS_PRE + 1536], *start = buf + LWS_PRE, *p = start,
	     *end = buf + sizeof(buf), esc[1200];
	lws_wsmsg_info_t info;

	p += lws_snprintf(p, lws_ptr_diff_size_t(end, p),
			  "{\"schema\":\"com.warmcat.sai.casualresult\","
			  "\"req\":\"%s\",",
			  lws_json_purify(esc, res->req, sizeof(esc) - 1, NULL));
	p += lws_snprintf(p, lws_ptr_diff_size_t(end, p),
			  "\"event_uuid\":\"%s\",",
			  lws_json_purify(esc, res->event_uuid, sizeof(esc) - 1,
					  NULL));
	p += lws_snprintf(p, lws_ptr_diff_size_t(end, p),
			  "\"task_uuid\":\"%s\",",
			  lws_json_purify(esc, res->task_uuid, sizeof(esc) - 1,
					  NULL));
	p += lws_snprintf(p, lws_ptr_diff_size_t(end, p),
			  "\"msg\":\"%s\",\"ok\":%d}",
			  lws_json_purify(esc, res->msg, sizeof(esc) - 1, NULL),
			  res->ok);

	memset(&info, 0, sizeof(info));
	info.private_source_idx		= SAI_WEBSRV_PB__GENERATED;
	info.buf			= (uint8_t *)start;
	info.len			= lws_ptr_diff_size_t(p, start);
	info.ss_flags			= LWSSS_FLAG_SOM | LWSSS_FLAG_EOM;

	if (sais_websrv_broadcast_REQUIRES_LWS_PRE(hsrv, &info) < 0)
		lwsl_warn("%s: buflist append failed\n", __func__);
}

/*
 * The uuid of the latest try of the task (taskname, platform) in the event db,
 * if there is one
 */
static int
sais_casual_find_task(sqlite3 *pdb, const char *taskname, const char *platform,
		      char *uuid, size_t uuid_len)
{
	sqlite3_stmt *sm = NULL;
	int ret = 1;

	if (sqlite3_prepare_v2(pdb, "SELECT uuid FROM tasks WHERE taskname = ? "
			       "AND platform = ? AND idle = 0 ORDER BY run DESC "
			       "LIMIT 1", -1, &sm, NULL) != SQLITE_OK)
		return 1;

	sqlite3_bind_text(sm, 1, taskname, -1, SQLITE_STATIC);
	sqlite3_bind_text(sm, 2, platform, -1, SQLITE_STATIC);

	if (sqlite3_step(sm) == SQLITE_ROW && sqlite3_column_text(sm, 0)) {
		lws_strncpy(uuid, (const char *)sqlite3_column_text(sm, 0),
			    uuid_len);
		ret = 0;
	}

	sqlite3_finalize(sm);

	return ret;
}

/*
 * A casual task: the seed task's configuration on the seed task's platform,
 * elaborated from the .sai.json that came with the last push to a scratch
 * branch of the seed's project, and built on that push's tree.
 *
 * All the casual tasks for one scratch push go in one SAI_ADHOC_CASUAL event,
 * on the scratch ref, so they're seen together under that branch.  It's made
 * empty when the push arrives, see sais_event_scratch_push(), or if the push
 * predates that, when the first one is asked for.  Asking again for one it
 * already has gives that task a new try, keeping the old ones, or with
 * ct->fresh, removes all its tries and starts it again, as for any other task.
 *
 * The browser only names the seed task, the scratch ref, and the hash it was
 * told the ref has; the repo, the tree and what's built come from our own
 * records.  res says how it went, for the user.
 *
 * The casual event is untrusted if the seed's event was, since its repo urls
 * come from that, or if the scratch push was, since the .sai.json saying what
 * to build came with it.  A push's casual event is only one of the same trust.
 */
sai_db_result_t
sais_event_casual_task(struct vhd *vhd, const sai_casualtask_t *ct,
		       sai_casualresult_t *res)
{
	char seed_event_uuid[33], esc[96], esc1[192], esc2[192], filt[640],
	     taskname[96], platform[96], *saifile = NULL;
	struct lwsac *ac_ev = NULL, *ac_task = NULL;
	lws_dll2_owner_t o_ev, o_task, owner;
	unsigned int base = 0, bad = 0;
	int n, has_event = 0, oes = 0, untrusted;
	sai_db_result_t r = SAI_DB_RESULT_ERROR;
	sqlite3_stmt *sm = NULL;
	size_t saifile_len = 0;
	sqlite3 *pdb = NULL;
	const char *branch;
	sai_event_t *e, ev;
	sai_task_t *seed_t;

	memset(res, 0, sizeof(*res));
	lws_strncpy(res->req, ct->req, sizeof(res->req));

	/*
	 * The ref is exported into the builder's git helper script; it has
	 * to be a full, safe refname, of a scratch branch.  strlen() ==
	 * sizeof - 1 means lws_struct truncated it on the way in.
	 */
	if (sais_validate_id(ct->seed_uuid, SAI_TASKID_LEN) ||
	    strncmp(ct->ref, "refs/heads/_", 12) || !sai_is_safe_ref(ct->ref) ||
	    strlen(ct->ref) >= sizeof(ct->ref) - 1 ||
	    !sai_is_git_hash(ct->hash)) {
		lwsl_notice("%s: malformed request\n", __func__);
		lws_strncpy(res->msg, "The request was malformed",
			    sizeof(res->msg));
		return SAI_DB_RESULT_ERROR;
	}
	branch = ct->ref + 11;

	/* the seed's event, for the repo */

	sai_task_uuid_to_event_uuid(seed_event_uuid, ct->seed_uuid);
	lws_sql_purify(esc, seed_event_uuid, sizeof(esc));
	lws_snprintf(filt, sizeof(filt), " and uuid='%s'", esc);
	n = lws_struct_sq3_deserialize(vhd->server.pdb, filt, NULL,
				       lsm_schema_sq3_map_event, &o_ev,
				       &ac_ev, 0, 1);
	if (n < 0 || !o_ev.head)
		goto no_seed;
	e = lws_container_of(o_ev.head, sai_event_t, list);

	/* the seed task, for its configuration and platform */

	if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
				     vhd->sqlite3_path_lhs, seed_event_uuid,
				     0, &pdb))
		goto no_seed;

	lws_sql_purify(esc, ct->seed_uuid, sizeof(esc));
	lws_snprintf(filt, sizeof(filt), " and uuid='%s'", esc);
	n = lws_struct_sq3_deserialize(pdb, filt, "run desc",
				       lsm_schema_sq3_map_task, &o_task,
				       &ac_task, 0, 1);
	sai_event_db_close(&vhd->sqlite3_cache, &pdb);
	if (n < 0 || !o_task.head)
		goto no_seed;
	seed_t = lws_container_of(o_task.head, sai_task_t, list);
	lws_strncpy(taskname, seed_t->taskname, sizeof(taskname));
	lws_strncpy(platform, seed_t->platform, sizeof(platform));

	/*
	 * The scratch push: still the one the browser was told about, and
	 * with a .sai.json
	 */

	if (sqlite3_prepare_v2(vhd->server.pdb, "SELECT hash, saifile, "
			       "ifnull(untrusted,0) FROM pushes WHERE "
			       "repo_name = ? AND ref = ?", -1,
			       &sm, NULL) != SQLITE_OK) {
		lwsl_err("%s: %s\n", __func__, sqlite3_errmsg(vhd->server.pdb));
		goto bail;
	}
	sqlite3_bind_text(sm, 1, e->repo_name, -1, SQLITE_STATIC);
	sqlite3_bind_text(sm, 2, ct->ref, -1, SQLITE_STATIC);

	if (sqlite3_step(sm) != SQLITE_ROW) {
		lws_snprintf(res->msg, sizeof(res->msg),
			     "There's no push of %s to build on", branch);
		goto bail;
	}

	if (!sqlite3_column_text(sm, 0) ||
	    strcmp((const char *)sqlite3_column_text(sm, 0), ct->hash)) {
		lws_snprintf(res->msg, sizeof(res->msg),
			     "%s was pushed again since, try again", branch);
		goto bail;
	}

	if (sqlite3_column_type(sm, 1) == SQLITE_NULL ||
	    sqlite3_column_bytes(sm, 1) <= 0) {
		lws_snprintf(res->msg, sizeof(res->msg),
			     "The push of %s came without a .sai.json", branch);
		goto bail;
	}

	saifile_len = (size_t)sqlite3_column_bytes(sm, 1);
	saifile = malloc(saifile_len);
	if (!saifile)
		goto bail;
	memcpy(saifile, sqlite3_column_blob(sm, 1), saifile_len);
	untrusted = e->untrusted || sqlite3_column_int(sm, 2);
	sqlite3_finalize(sm);
	sm = NULL;

	/* the push's casual event, if it has one already */

	lws_sql_purify(esc, e->repo_name, sizeof(esc));
	lws_sql_purify(esc1, ct->ref, sizeof(esc1));
	lws_sql_purify(esc2, ct->hash, sizeof(esc2));
	lws_snprintf(filt, sizeof(filt), " and repo_name='%s' and ref='%s' "
		     "and hash='%s' and adhoc=%d and state != %d and "
		     "ifnull(pruned,0)=0 and ifnull(untrusted,0)=%d", esc, esc1,
		     esc2, SAI_ADHOC_CASUAL, SAIES_DELETED, untrusted ? 1 : 0);
	n = lws_struct_sq3_deserialize(vhd->server.pdb, filt, "created desc",
				       lsm_schema_sq3_map_event, &owner,
				       &ac_ev, 0, 1);
	if (n < 0)
		goto bail;

	if (owner.head) {
		ev = *lws_container_of(owner.head, sai_event_t, list);
		has_event = 1;
		oes = (int)ev.state;

		if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
					     vhd->sqlite3_path_lhs, ev.uuid, 0,
					     &pdb)) {
			lwsl_err("%s: unable to open event db %s\n", __func__,
				 ev.uuid);
			goto bail;
		}

		if (!sais_casual_find_task(pdb, taskname, platform,
					   res->task_uuid,
					   sizeof(res->task_uuid))) {
			sai_event_db_close(&vhd->sqlite3_cache, &pdb);

			/*
			 * It already has it: it's another try of it, or with
			 * fresh, it's from scratch
			 */
			lws_strncpy(res->event_uuid, ev.uuid,
				    sizeof(res->event_uuid));

			if ((ct->fresh ?
			     sais_task_remove_all_tries(vhd, res->task_uuid) :
			     sais_task_clear_build_and_logs(vhd, res->task_uuid,
							    0)) !=
							SAI_DB_RESULT_OK) {
				lws_snprintf(res->msg, sizeof(res->msg),
					     "Unable to restart %s on %s",
					     taskname, platform);
				goto bail;
			}

			lws_snprintf(res->msg, sizeof(res->msg),
				     ct->fresh ? "%s on %s starts again from "
						 "scratch on %s" :
						 "%s on %s gets another try "
						 "on %s",
				     taskname, platform, branch);
			res->ok = 1;
			r = SAI_DB_RESULT_OK;
			goto bail;
		}

		/* the new task goes after the ones it has */

		if (sqlite3_exec(pdb, "SELECT ifnull(max(_lws_idx), -1) + 1 "
				 "FROM tasks", sql3_get_integer_cb, &base,
				 NULL) != SQLITE_OK)
			base = 0;
		sai_event_db_close(&vhd->sqlite3_cache, &pdb);
	} else {
		/* the push doesn't have a casual event yet */

		memset(&ev, 0, sizeof(ev));
		lws_strncpy(ev.repo_name, e->repo_name, sizeof(ev.repo_name));
		lws_strncpy(ev.repo_fetchurl, e->repo_fetchurl,
			    sizeof(ev.repo_fetchurl));
		lws_strncpy(ev.repo_weburl, e->repo_weburl,
			    sizeof(ev.repo_weburl));
		lws_strncpy(ev.ref, ct->ref, sizeof(ev.ref));
		lws_strncpy(ev.hash, ct->hash, sizeof(ev.hash));
		ev.sec = e->sec;
		ev.adhoc = SAI_ADHOC_CASUAL;
		ev.untrusted = untrusted;
		sai_uuid16_create(vhd->context, ev.uuid);
		ev.created = (unsigned long long)lws_now_secs();
		ev.state = SAIES_WAITING;
	}
	lws_dll2_clear(&ev.list);
	lws_dll2_owner_clear(&ev.watcher_owner);

	/*
	 * See that the pushed tree's .sai.json still has the configuration,
	 * and the platform, before we make anything
	 */

	n = sais_saifile_casual(vhd, &ev, saifile, saifile_len, taskname,
				platform, (int)base, 1);
	if (n < 0) {
		lws_snprintf(res->msg, sizeof(res->msg),
			     "The .sai.json pushed to %s can't be used", branch);
		goto bail;
	}
	if (!n) {
		lws_snprintf(res->msg, sizeof(res->msg),
			     "The .sai.json pushed to %s has no %s on %s",
			     branch, taskname, platform);
		goto bail;
	}

	if (!has_event) {
		lws_dll2_owner_clear(&owner);
		lws_dll2_add_head(&ev.list, &owner);

		if (lws_struct_sq3_serialize(vhd->server.pdb,
					     lsm_schema_sq3_map_event,
					     &owner, 0) < 0) {
			lwsl_err("%s: unable to create event\n", __func__);
			goto bail;
		}
		lws_dll2_remove(&ev.list);
	}

	n = sais_saifile_casual(vhd, &ev, saifile, saifile_len, taskname,
				platform, (int)base, 0);
	if (n <= 0) {
		lwsl_err("%s: unable to create %s on %s in %s\n", __func__,
			 taskname, platform, ev.uuid);
		lws_snprintf(res->msg, sizeof(res->msg),
			     "Unable to create %s on %s", taskname, platform);
		if (!has_event)
			/* nothing's in it, don't leave it lying around */
			sais_event_delete(vhd, ev.uuid);
		goto bail;
	}

	/*
	 * If its configuration runs after another, the casual event needs a
	 * task of that one for it to run after: otherwise it's removed again
	 */
	if (sais_task_gates_resolve(vhd, ev.uuid) > 0) {
		lws_snprintf(res->msg, sizeof(res->msg),
			     "%s runs after another configuration, which has "
			     "to be queued on %s first", taskname, branch);
		if (!has_event)
			/* nothing's in it, don't leave it lying around */
			sais_event_delete(vhd, ev.uuid);
		goto bail;
	}

	lws_strncpy(res->event_uuid, ev.uuid, sizeof(res->event_uuid));

	if (!sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
				      vhd->sqlite3_path_lhs, ev.uuid, 0,
				      &pdb)) {
		sais_casual_find_task(pdb, taskname, platform, res->task_uuid,
				      sizeof(res->task_uuid));

		if (has_event && sqlite3_exec(pdb, "SELECT count(*) FROM "
			"(SELECT max(run), state FROM tasks WHERE idle=0 "
			"GROUP BY uuid) WHERE state == 4",
			sql3_get_integer_cb, &bad, NULL) != SQLITE_OK)
			bad = 0;

		sai_event_db_close(&vhd->sqlite3_cache, &pdb);
	}

	if (has_event && (oes == SAIES_SUCCESS || oes == SAIES_FAIL ||
			  oes == SAIES_CANCELLED)) {
		/*
		 * The event had finished, it hasn't any more: it has to be in
		 * a state tasks are offered from again
		 */
		oes = bad ? SAIES_BEING_BUILT_HAS_FAILURES : SAIES_BEING_BUILT;

		lws_snprintf(filt, sizeof(filt), "update events set "
			     "state=%d,last_updated=%llu where uuid='%s'", oes,
			     (unsigned long long)lws_now_secs(), ev.uuid);
		sai_sqlite3_statement(vhd->server.pdb, filt,
				      "casual event state");
	}

	/*
	 * Whether or not its state changed, the event has a new task the
	 * browsers showing it need to hear about
	 */
	sais_eventchange(vhd->h_ss_websrv, ev.uuid,
			 has_event ? oes : SAIES_WAITING);

	lwsl_notice("%s: casual %s on %s in %s, %s %s\n", __func__, taskname,
		    platform, ev.uuid, ev.repo_name, ct->ref);

	/*
	 * Let sai-power / builders know there's something new
	 */
	sais_platforms_with_tasks_pending(vhd);
	lws_sul_schedule(vhd->context, 0, &vhd->sul_central, sais_central_cb,
			 1 * LWS_US_PER_SEC);

	lws_snprintf(res->msg, sizeof(res->msg), "%s on %s queued on %s",
		     taskname, platform, branch);
	res->ok = 1;
	r = SAI_DB_RESULT_OK;
	goto bail;

no_seed:
	lws_strncpy(res->msg, "The task to copy is no longer stored",
		    sizeof(res->msg));

bail:
	if (sm)
		sqlite3_finalize(sm);
	free(saifile);
	lwsac_free(&ac_task);
	lwsac_free(&ac_ev);

	return r;
}

/*
 * A push to a scratch branch builds nothing, but it gets its casual event
 * straight away, still empty: so the push is seen under its branch with its
 * hash, and that branch comes to the top of the branch list, as it would for
 * a push that's built.  It confirms the tree any casual tasks asked for on the
 * branch now will be built on.  sais_event_casual_task() finds it and puts
 * them in it.
 *
 * Only the branch's last push is kept like that: the empty casual events of
 * its earlier pushes are deleted.  The ones that were given casual tasks are
 * left alone, they have what was built in them.
 *
 * If the tree was pushed to the branch before and its event is still there,
 * that's the push's event again, it's only made the newest on the branch, so
 * long as it was pushed with the same trust as this time.
 *
 * e is the push's notification; we only take its repo, ref, hash, sec and
 * untrusted.
 */
int
sais_event_scratch_push(struct vhd *vhd, const sai_event_t *e)
{
	struct lwsac *ac = NULL;
	lws_dll2_owner_t owner;
	sqlite3 *pdb = NULL;
	char filt[512], esc[96], esc1[192], again[33];
	int n, again_state = 0;
	sai_event_t ev;

	again[0] = '\0';
	lws_sql_purify(esc, e->repo_name, sizeof(esc));
	lws_sql_purify(esc1, e->ref, sizeof(esc1));
	lws_snprintf(filt, sizeof(filt), " and repo_name='%s' and ref='%s' "
		     "and adhoc=%d and state != %d and ifnull(pruned,0)=0",
		     esc, esc1, SAI_ADHOC_CASUAL, SAIES_DELETED);
	n = lws_struct_sq3_deserialize(vhd->server.pdb, filt, NULL,
				       lsm_schema_sq3_map_event, &owner,
				       &ac, 0, 100);
	if (n < 0) {
		lwsl_err("%s: unable to list %s %s casual events\n", __func__,
			 e->repo_name, e->ref);
		return 1;
	}

	lws_start_foreach_dll(struct lws_dll2 *, p, owner.head) {
		sai_event_t *pe = lws_container_of(p, sai_event_t, list);
		unsigned int tasks = 1;

		if (!strcmp(pe->hash, e->hash) &&
		    !pe->untrusted == !e->untrusted) {
			/* this tree was pushed here before, it has one */
			lws_strncpy(again, pe->uuid, sizeof(again));
			again_state = (int)pe->state;
			continue;
		}

		if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
					     vhd->sqlite3_path_lhs, pe->uuid, 0,
					     &pdb))
			/* we can't see what it has, leave it be */
			continue;

		if (sqlite3_exec(pdb, "SELECT count(*) FROM tasks",
				 sql3_get_integer_cb, &tasks, NULL) != SQLITE_OK)
			tasks = 1;
		sai_event_db_close(&vhd->sqlite3_cache, &pdb);

		if (!tasks) {
			lwsl_notice("%s: %s %s: dropping empty %s for %s\n",
				    __func__, e->repo_name, e->ref, pe->uuid,
				    pe->hash);
			sais_event_delete(vhd, pe->uuid);
		}
	} lws_end_foreach_dll(p);

	lwsac_free(&ac);

	if (again[0]) {
		lws_sql_purify(esc, again, sizeof(esc));
		lws_snprintf(filt, sizeof(filt), "update events set "
			     "created=%llu where uuid='%s'",
			     (unsigned long long)lws_now_secs(), esc);
		sai_sqlite3_statement(vhd->server.pdb, filt,
				      "scratch push again");
		sais_eventchange(vhd->h_ss_websrv, again, again_state);

		return 0;
	}

	memset(&ev, 0, sizeof(ev));
	lws_strncpy(ev.repo_name, e->repo_name, sizeof(ev.repo_name));
	lws_strncpy(ev.repo_fetchurl, e->repo_fetchurl,
		    sizeof(ev.repo_fetchurl));
	lws_strncpy(ev.repo_weburl, e->repo_weburl, sizeof(ev.repo_weburl));
	lws_strncpy(ev.ref, e->ref, sizeof(ev.ref));
	lws_strncpy(ev.hash, e->hash, sizeof(ev.hash));
	ev.sec = e->sec;
	ev.adhoc = SAI_ADHOC_CASUAL;
	ev.untrusted = e->untrusted;
	sai_uuid16_create(vhd->context, ev.uuid);
	ev.created = (unsigned long long)lws_now_secs();
	/*
	 * Not an open state: it has nothing to build, and there's one of these
	 * for each scratch branch for good, they mustn't take up the places of
	 * events with work in the scans for open events, eg, in s-task.c and
	 * s-plan.c.  sais_event_casual_task() opens it again when it's given a
	 * task.  It's neither a pass nor a fail to the browser.
	 */
	ev.state = SAIES_CANCELLED;

	/*
	 * Its db too, with no tasks in it: what looks at an event, eg, the
	 * browser selecting it, or adding casual tasks to it, expects one
	 */
	if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
				     vhd->sqlite3_path_lhs, ev.uuid, 1, &pdb)) {
		lwsl_err("%s: unable to create event db %s\n", __func__,
			 ev.uuid);
		return 1;
	}
	sai_event_db_close(&vhd->sqlite3_cache, &pdb);

	lws_dll2_owner_clear(&owner);
	lws_dll2_add_head(&ev.list, &owner);
	if (lws_struct_sq3_serialize(vhd->server.pdb, lsm_schema_sq3_map_event,
				     &owner, 0) < 0) {
		lwsl_err("%s: unable to create event\n", __func__);
		sai_event_db_delete_database(vhd->sqlite3_path_lhs, ev.uuid);
		return 1;
	}

	lwsl_notice("%s: %s %s %s: empty casual event %s\n", __func__,
		    ev.repo_name, ev.ref, ev.hash, ev.uuid);

	sais_eventchange(vhd->h_ss_websrv, ev.uuid, SAIES_CANCELLED);

	return 0;
}

sai_db_result_t
sais_event_reset(struct vhd *vhd, const char *event_uuid)
{
	struct lwsac *ac = NULL;
	sqlite3 *pdb = NULL;
	lws_dll2_owner_t o;
	char *err = NULL;
	int ret;

	if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
			      vhd->sqlite3_path_lhs, event_uuid, 0, &pdb))
		return SAI_DB_RESULT_ERROR;

	if (lws_struct_sq3_deserialize(pdb, " and run=(select max(run) from tasks t2 where t2.uuid=tasks.uuid)", NULL,
				       lsm_schema_sq3_map_task,
				       &o, &ac, 0, 999) >= 0) {

		ret = sqlite3_exec(pdb, "BEGIN TRANSACTION", NULL, NULL, &err);
		if (ret != SQLITE_OK) {
			sai_event_db_close(&vhd->sqlite3_cache, &pdb);
			lwsac_free(&ac);
			sqlite3_free(err);
			if (ret == SQLITE_BUSY)
				return SAI_DB_RESULT_BUSY;
			return SAI_DB_RESULT_ERROR;
		}
		sqlite3_free(err);

		lws_start_foreach_dll(struct lws_dll2 *, p, o.head) {
			sai_task_t *t = lws_container_of(p, sai_task_t, list);
			if (sais_task_clear_build_and_logs(vhd, t->uuid, 0) == SAI_DB_RESULT_BUSY) {
				sqlite3_exec(pdb, "END TRANSACTION", NULL, NULL, &err);
				sqlite3_free(err);
				sai_event_db_close(&vhd->sqlite3_cache, &pdb);
				lwsac_free(&ac);
				return SAI_DB_RESULT_BUSY;
			}
		} lws_end_foreach_dll(p);

		ret = sqlite3_exec(pdb, "END TRANSACTION", NULL, NULL, &err);
		if (ret != SQLITE_OK) {
			sai_event_db_close(&vhd->sqlite3_cache, &pdb);
			lwsac_free(&ac);
			sqlite3_free(err);
			if (ret == SQLITE_BUSY)
				return SAI_DB_RESULT_BUSY;
			return SAI_DB_RESULT_ERROR;
		}
		sqlite3_free(err);
	}

	sai_event_db_close(&vhd->sqlite3_cache, &pdb);
	lwsac_free(&ac);

	return SAI_DB_RESULT_OK;
}

sai_db_result_t
sais_event_delete(struct vhd *vhd, const char *event_uuid)
{
	char qu[128], esc[96], pre[LWS_PRE + 128];
	lws_wsmsg_info_t info;
	sqlite3 *pdb = NULL;
	char *err = NULL;
	sqlite3_stmt *sm;
	size_t len;
	int ret;

	lws_sql_purify(esc, event_uuid, sizeof(esc));

	/* 1. Mark event as SAIES_DELETED immediately so it disappears from UI */
	lws_snprintf(qu, sizeof(qu), "update events set state=%d where uuid='%s'", SAIES_DELETED, esc);
	ret = sqlite3_exec(vhd->server.pdb, qu, NULL, NULL, &err);
	if (ret != SQLITE_OK) {
		if (ret == SQLITE_BUSY) {
			sqlite3_free(err);
			return SAI_DB_RESULT_BUSY;
		}
		lwsl_err("%s: evdel mark uuid %s, sq3 err %s\n", __func__, esc, err);
		sqlite3_free(err);
		return SAI_DB_RESULT_ERROR;
	}

	/* 2. Broadcast change to UI */
	sais_eventchange(vhd->h_ss_websrv, event_uuid, SAIES_DELETED);

	len = (size_t)lws_snprintf(pre + LWS_PRE, sizeof(pre) - LWS_PRE,
			"{\"schema\":\"sai-overview\"}");

	memset(&info, 0, sizeof(info));
	info.private_source_idx		= SAI_WEBSRV_PB__GENERATED;
	info.buf			= (uint8_t *)pre + LWS_PRE;
	info.len			= len;
	info.ss_flags			= LWSSS_FLAG_SOM | LWSSS_FLAG_EOM;

	if (sais_websrv_broadcast_REQUIRES_LWS_PRE(vhd->h_ss_websrv, &info) < 0) {
		lwsl_err("%s: unable to broadcast\n", __func__);
		return SAI_DB_RESULT_ERROR;
	}

	/* 3. Drop active builders gracefully without loading huge JSON objects */
	if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
			      vhd->sqlite3_path_lhs, event_uuid, 0, &pdb) == 0) {
		lws_snprintf(qu, sizeof(qu), "SELECT uuid FROM tasks WHERE state != 0 AND state != 3 AND state != 4 AND state != 5 AND state != 11 "
					     "AND run=(SELECT max(run) FROM tasks t2 WHERE t2.uuid = tasks.uuid)");
		if (sqlite3_prepare_v2(pdb, qu, -1, &sm, NULL) == SQLITE_OK) {
			while (sqlite3_step(sm) == SQLITE_ROW) {
				const unsigned char *task_uuid = sqlite3_column_text(sm, 0);
				if (task_uuid)
					sais_task_cancel(vhd, (const char *)task_uuid, 0, 1);
			}
			sqlite3_finalize(sm);
		}
		sai_event_db_close(&vhd->sqlite3_cache, &pdb);
	}

	/* 
	 * Incrementally garbage collect the tasks later in sais_central_cb, 
	 * which eventually drops the DB and erases the event row entirely.
	 */
	lws_sul_schedule(vhd->context, 0, &vhd->sul_gc_events,
			 sais_central_gc_deleted_events_cb, 1);

	/*
	 * Recompute startable task platforms and broadcast to all sai-power,
	 * after there has been a change in tasks
	 */
	sais_platforms_with_tasks_pending(vhd);

	return SAI_DB_RESULT_OK;
}

sai_db_result_t
sais_plat_reset(struct vhd *vhd, const char *event_uuid, const char *platform)
{
	char filt[256], esc[96];
	struct lwsac *ac = NULL;
	sqlite3 *pdb = NULL;
	lws_dll2_owner_t o;
	char *err = NULL;
	int ret;

	if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
			      vhd->sqlite3_path_lhs, event_uuid, 0, &pdb))
		return SAI_DB_RESULT_ERROR;

	lws_sql_purify(esc, platform, sizeof(esc));
	lws_snprintf(filt, sizeof(filt), " and platform='%s' and run=(select max(run) from tasks t2 where t2.uuid=tasks.uuid)", esc);

	if (lws_struct_sq3_deserialize(pdb, filt, NULL,
				       lsm_schema_sq3_map_task,
				       &o, &ac, 0, 999) >= 0) {
		ret = sqlite3_exec(pdb, "BEGIN TRANSACTION", NULL, NULL, &err);
		if (ret != SQLITE_OK) {
			sai_event_db_close(&vhd->sqlite3_cache, &pdb);
			lwsac_free(&ac);
			sqlite3_free(err);
			if (ret == SQLITE_BUSY)
				return SAI_DB_RESULT_BUSY;
			return SAI_DB_RESULT_ERROR;
		}
		sqlite3_free(err);

		lws_start_foreach_dll(struct lws_dll2 *, p, o.head) {
			sai_task_t *t = lws_container_of(p, sai_task_t, list);
			if (sais_task_clear_build_and_logs(vhd, t->uuid, 0) == SAI_DB_RESULT_BUSY) {
				sqlite3_exec(pdb, "END TRANSACTION", NULL, NULL, &err);
				sqlite3_free(err);
				sai_event_db_close(&vhd->sqlite3_cache, &pdb);
				lwsac_free(&ac);
				return SAI_DB_RESULT_BUSY;
			}
		} lws_end_foreach_dll(p);

		ret = sqlite3_exec(pdb, "END TRANSACTION", NULL, NULL, &err);
		if (ret != SQLITE_OK) {
			sai_event_db_close(&vhd->sqlite3_cache, &pdb);
			lwsac_free(&ac);
			sqlite3_free(err);
			if (ret == SQLITE_BUSY)
				return SAI_DB_RESULT_BUSY;
			return SAI_DB_RESULT_ERROR;
		}
		sqlite3_free(err);
	}

	sai_event_db_close(&vhd->sqlite3_cache, &pdb);
	lwsac_free(&ac);

	return SAI_DB_RESULT_OK;
}



