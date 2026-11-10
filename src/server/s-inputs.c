/*
 * Sai server - ./src/server/s-inputs.c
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
 * Inputs: the builder of a task that runs after another fetches that task's
 * artifacts from us before the task's first step, see s-gate.c and the
 * protocol in private.h.
 *
 * The builder only says which task it's running, with the task's upload
 * nonce to prove it was given it.  Whose artifacts it gets comes from that
 * task's row: the task it runs after, and only that task's latest run, which
 * has to have succeeded.  If the same name was uploaded more than once in the
 * run, eg, after more than one step, it gets the last.
 *
 * The artifacts can be large, so they're sent from their blobs a chunk at a
 * time as the connection becomes writable.
 */

#include <libwebsockets.h>
#include <string.h>

#include "s-private.h"

/* the most we send in one ws message */
#define SAIS_INPUTS_TX_CHUNK		(64 * 1024)
/* how long the builder has to hang up after the last message */
#define SAIS_INPUTS_LINGER_SECS		30

typedef struct sais_input_file {
	lws_dll2_t		list;
	uint64_t		rowid;
	uint64_t		len;
	char			name[65];
} sais_input_file_t;

struct sais_inputs_session {
	lws_dll2_owner_t	files;		/* sais_input_file_t to send */
	struct lwsac		*ac;

	sqlite3			*pdb;		/* the event's db */
	sqlite3_blob		*blob;		/* of the file being sent */
	sais_input_file_t	*cur;		/* the file being sent */
	uint64_t		ofs;		/* how far into it */

	uint8_t			*txb;		/* LWS_PRE + chunk */

	char			task_uuid[65];
	char			err[128];
	int			count;
	char			done;
};

static int
sais_inputs_send_json(struct pss *pss, const sai_input_t *in)
{
	sais_inputs_session_t *ps = pss->inputs;
	lws_struct_serialize_t *js;
	size_t w = 0;

	js = lws_struct_json_serialize_create(lsm_schema_input,
					      LWS_ARRAY_SIZE(lsm_schema_input),
					      0, in);
	if (!js)
		return -1;

	if (lws_struct_json_serialize(js, ps->txb + LWS_PRE,
				      SAIS_INPUTS_TX_CHUNK, &w) !=
						LSJS_RESULT_FINISH) {
		lws_struct_json_serialize_destroy(&js);
		return -1;
	}
	lws_struct_json_serialize_destroy(&js);

	if (lws_write(pss->wsi, ps->txb + LWS_PRE, w, LWS_WRITE_TEXT) < (int)w)
		return -1;

	return 0;
}

/* the last message: how many we sent, or why we couldn't */

static int
sais_inputs_send_end(struct pss *pss)
{
	sais_inputs_session_t *ps = pss->inputs;
	sai_input_t in;

	memset(&in, 0, sizeof(in));
	in.end = 1;
	in.count = ps->count;
	lws_strncpy(in.err, ps->err, sizeof(in.err));

	ps->done = 1;

	if (ps->err[0])
		lwsl_notice("%s: %s: %s\n", __func__, ps->task_uuid, ps->err);
	else
		lwsl_notice("%s: %s: sent %d inputs\n", __func__,
			    ps->task_uuid, ps->count);

	if (sais_inputs_send_json(pss, &in))
		return -1;

	/* it hangs up once it has it, but not forever */
	lws_set_timeout(pss->wsi, PENDING_TIMEOUT_USER_OK,
			SAIS_INPUTS_LINGER_SECS);

	return 0;
}

int
sais_inputs_tx(struct vhd *vhd, struct pss *pss)
{
	sais_inputs_session_t *ps = pss->inputs;
	sai_input_t in;
	size_t n;

	if (ps->done)
		return 0;

	if (!ps->cur) {
		/* on to the next file, if any */

		if (ps->err[0] || !ps->files.head)
			return sais_inputs_send_end(pss);

		ps->cur = lws_container_of(ps->files.head, sais_input_file_t,
					   list);
		lws_dll2_remove(&ps->cur->list);
		ps->ofs = 0;

		if (ps->cur->len &&
		    sqlite3_blob_open(ps->pdb, "main", "artifacts", "blob",
				      (sqlite3_int64)ps->cur->rowid, 0,
				      &ps->blob) != SQLITE_OK) {
			lws_snprintf(ps->err, sizeof(ps->err),
				     "Unable to read the artifact %s",
				     ps->cur->name);
			ps->blob = NULL;
			return sais_inputs_send_end(pss);
		}

		memset(&in, 0, sizeof(in));
		lws_strncpy(in.name, ps->cur->name, sizeof(in.name));
		in.len = ps->cur->len;
		ps->count++;

		if (sais_inputs_send_json(pss, &in))
			return -1;

		if (!ps->cur->len)
			ps->cur = NULL;

		lws_callback_on_writable(pss->wsi);

		return 0;
	}

	/* the next chunk of the file */

	n = SAIS_INPUTS_TX_CHUNK;
	if (n > ps->cur->len - ps->ofs)
		n = (size_t)(ps->cur->len - ps->ofs);

	if (sqlite3_blob_read(ps->blob, ps->txb + LWS_PRE, (int)n,
			      (int)ps->ofs) != SQLITE_OK) {
		lwsl_err("%s: blob read of %s failed\n", __func__,
			 ps->cur->name);
		/* we're part way through a file, we can only hang up */
		return -1;
	}

	if (lws_write(pss->wsi, ps->txb + LWS_PRE, n, LWS_WRITE_BINARY) <
								(int)n)
		return -1;

	ps->ofs += n;
	if (ps->ofs == ps->cur->len) {
		sqlite3_blob_close(ps->blob);
		ps->blob = NULL;
		ps->cur = NULL;
	}

	lws_callback_on_writable(pss->wsi);

	return 0;
}

/*
 * List what the task gets: the latest of each name its producer's latest run
 * uploaded.  Problems that the builder should hear about go in ps->err.
 */

static int
sais_inputs_list(sais_inputs_session_t *ps, const char *producer)
{
	sais_input_file_t *f;
	sqlite3_stmt *sm;
	int run = -1, state = -1;

	if (sqlite3_prepare_v2(ps->pdb, "SELECT state, run FROM tasks WHERE "
			       "uuid = ? ORDER BY run DESC LIMIT 1", -1, &sm,
			       NULL) != SQLITE_OK)
		return -1;
	sqlite3_bind_text(sm, 1, producer, -1, SQLITE_STATIC);
	if (sqlite3_step(sm) == SQLITE_ROW) {
		state = sqlite3_column_int(sm, 0);
		run = sqlite3_column_int(sm, 1);
	}
	sqlite3_finalize(sm);

	if (state != SAIES_SUCCESS) {
		lws_strncpy(ps->err, "The task it runs after hasn't succeeded",
			    sizeof(ps->err));
		return 0;
	}

	if (sqlite3_prepare_v2(ps->pdb, "SELECT rowid, blob_filename, "
			       "ifnull(length(blob), 0) FROM artifacts WHERE "
			       "rowid IN (SELECT max(rowid) FROM artifacts "
			       "WHERE task_uuid = ?1 AND run = ?2 GROUP BY "
			       "blob_filename) ORDER BY rowid", -1, &sm,
			       NULL) != SQLITE_OK)
		return -1;
	sqlite3_bind_text(sm, 1, producer, -1, SQLITE_STATIC);
	sqlite3_bind_int(sm, 2, run);

	while (sqlite3_step(sm) == SQLITE_ROW) {
		const char *name = (const char *)sqlite3_column_text(sm, 1);

		if (!sai_input_name_ok(name)) {
			lwsl_notice("%s: skipping artifact '%s', not a usable "
				    "name\n", __func__, name ? name : "");
			continue;
		}

		f = lwsac_use_zero(&ps->ac, sizeof(*f), 2048);
		if (!f) {
			sqlite3_finalize(sm);
			return -1;
		}
		f->rowid = (uint64_t)sqlite3_column_int64(sm, 0);
		f->len = (uint64_t)sqlite3_column_int64(sm, 2);
		lws_strncpy(f->name, name, sizeof(f->name));
		lws_dll2_add_tail(&f->list, &ps->files);
	}
	sqlite3_finalize(sm);

	return 0;
}

/*
 * A builder connection sent the inputs hello: check it's for a real task that
 * runs after another, that it has the nonce for, and turn the connection into
 * sending it that task's artifacts.  -1 to drop the connection.
 */

int
sais_inputs_hello(struct vhd *vhd, struct pss *pss,
		  const sai_pool_hello_t *hello)
{
	char event_uuid[33], esc[96], filt[128], producer[65];
	struct lwsac *ac = NULL;
	sais_inputs_session_t *ps;
	lws_dll2_owner_t o;
	sai_task_t *t;
	int n;

	if (pss->inputs || pss->pool ||
	    sais_validate_id(hello->task_uuid, SAI_TASKID_LEN)) {
		lwsl_notice("%s: bad inputs hello\n", __func__);
		return -1;
	}

	ps = malloc(sizeof(*ps));
	if (!ps)
		return -1;
	memset(ps, 0, sizeof(*ps));
	lws_strncpy(ps->task_uuid, hello->task_uuid, sizeof(ps->task_uuid));

	sai_task_uuid_to_event_uuid(event_uuid, hello->task_uuid);
	if (sai_event_db_ensure_open(vhd->context, &vhd->sqlite3_cache,
				     vhd->sqlite3_path_lhs, event_uuid, 0,
				     &ps->pdb))
		goto bail;

	lws_sql_purify(esc, hello->task_uuid, sizeof(esc));
	lws_snprintf(filt, sizeof(filt), " and uuid='%s'", esc);
	n = lws_struct_sq3_deserialize(ps->pdb, filt, "run desc",
				       lsm_schema_sq3_map_task, &o, &ac, 0, 1);
	if (n < 0 || !o.head)
		goto bail;
	t = lws_container_of(o.head, sai_task_t, list);

	/* both fixed 32-char hex in 33-byte arrays */
	if (lws_timingsafe_bcmp(t->art_up_nonce, hello->nonce, 32)) {
		lwsl_notice("%s: inputs hello nonce mismatch\n", __func__);
		goto bail;
	}

	if (sais_validate_id(t->after_uuid, SAI_TASKID_LEN)) {
		lwsl_notice("%s: task %s doesn't run after anything\n",
			    __func__, hello->task_uuid);
		goto bail;
	}
	lws_strncpy(producer, t->after_uuid, sizeof(producer));
	lwsac_free(&ac);

	ps->txb = malloc(LWS_PRE + SAIS_INPUTS_TX_CHUNK);
	if (!ps->txb || sais_inputs_list(ps, producer))
		goto bail;

	pss->inputs = ps;

	/*
	 * It's not a builder platform connection: take it off that list, so
	 * nothing meant for builders gets queued on it, and drop anything that
	 * already was, as for a pool sync
	 */

	lws_dll2_remove(&pss->same);
	lws_dll2_add_tail(&pss->same, &vhd->inputs_conns);

	lws_start_foreach_dll_safe(struct lws_dll2 *, d, d1,
				   pss->viewer_state_owner.head) {
		lws_dll2_remove(d);
		free(lws_container_of(d, sai_viewer_state_t, list));
	} lws_end_foreach_dll_safe(d, d1);

	lws_start_foreach_dll_safe(struct lws_dll2 *, d, d1,
				   pss->task_cancel_owner.head) {
		lws_dll2_remove(d);
		free(lws_container_of(d, sai_cancel_t, list));
	} lws_end_foreach_dll_safe(d, d1);

	lwsl_notice("%s: %s fetching %d inputs from %s for %s\n", __func__,
		    pss->peer_ip, (int)ps->files.count, producer, ps->task_uuid);

	lws_callback_on_writable(pss->wsi);

	return 0;

bail:
	lwsac_free(&ac);
	lwsl_notice("%s: refusing inputs for %s\n", __func__,
		    hello->task_uuid);
	pss->inputs = ps;
	sais_inputs_session_destroy(vhd, pss);

	return -1;
}

void
sais_inputs_session_destroy(struct vhd *vhd, struct pss *pss)
{
	sais_inputs_session_t *ps = pss->inputs;

	if (!ps)
		return;

	if (ps->blob)
		sqlite3_blob_close(ps->blob);
	if (ps->pdb)
		sai_event_db_close(&vhd->sqlite3_cache, &ps->pdb);
	lwsac_free(&ps->ac);
	free(ps->txb);
	free(ps);
	pss->inputs = NULL;
}
