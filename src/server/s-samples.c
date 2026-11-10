/*
 * Sai server - ./src/server/s-samples.c
 *
 * Copyright (C) 2026 Andy Green <andy@warmcat.com>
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
 * The samples db: what each machine and the steps on it were measured doing,
 * every few seconds while it had steps running, see sai_sample_t and the
 * builder's b-sample.c.
 *
 * build_metrics has a row for a step once it's over, its totals, and the
 * planner's idea of a machine is made from those.  This is the machine's own
 * account as it went along, which nothing the planner believes went into: how
 * much of its cpu was busy over an event says how well the event was fitted
 * onto it, and a step's samples in order are the shape of what it used, where
 * it was held up for the disk, and where it wanted cores it wasn't given.
 *
 * Two tables, both by machine (sai_plat_t.hardware) and the time the sample
 * arrived: samples, a row for the machine, and step_samples, a row for each
 * step it had running for us.  Rows are kept for SAIS_SAMPLES_KEEP_SECS.
 */

#include <libwebsockets.h>
#include <string.h>

#include "s-private.h"

/* how long rows are kept, and how often the old ones are cleared out */
#define SAIS_SAMPLES_KEEP_SECS		(14 * 24 * 3600)
#define SAIS_SAMPLES_PRUNE_US		(3600ll * LWS_US_PER_SEC)
/* a builder sending them closer together than this is ignored */
#define SAIS_SAMPLES_MIN_GAP_US		(1 * LWS_US_PER_SEC)
/* the longest interval one is believed to cover */
#define SAIS_SAMPLES_MAX_MS		(120 * 1000)

static void
sais_samples_prune_cb(lws_sorted_usec_list_t *sul)
{
	struct vhd *vhd = lws_container_of(sul, struct vhd, sul_samples_prune);
	uint64_t before = (sais_utc_us() / 1000) -
			  ((uint64_t)SAIS_SAMPLES_KEEP_SECS * 1000);
	char q[128];

	if (!vhd->pdb_samples)
		return;

	lws_snprintf(q, sizeof(q), "DELETE FROM samples WHERE unix_ms < %llu",
		     (unsigned long long)before);
	sai_sqlite3_statement(vhd->pdb_samples, q, "prune samples");

	lws_snprintf(q, sizeof(q), "DELETE FROM step_samples WHERE "
		     "unix_ms < %llu", (unsigned long long)before);
	sai_sqlite3_statement(vhd->pdb_samples, q, "prune step samples");

	lws_sul_schedule(vhd->context, 0, &vhd->sul_samples_prune,
			 sais_samples_prune_cb, SAIS_SAMPLES_PRUNE_US);
}

int
sais_samples_db_init(struct vhd *vhd)
{
	char db_path[PATH_MAX];
	int rc;

	if (vhd->pdb_samples)
		return 0;

	if (!vhd->sqlite3_path_lhs)
		return 0;

	lws_snprintf(db_path, sizeof(db_path), "%s-samples.sqlite3",
		     vhd->sqlite3_path_lhs);

	rc = sqlite3_open(db_path, &vhd->pdb_samples);
	if (rc != SQLITE_OK) {
		lwsl_err("%s: cannot open database %s: %s\n", __func__,
			 db_path, sqlite3_errmsg(vhd->pdb_samples));
		goto bail;
	}

	sqlite3_busy_timeout(vhd->pdb_samples, SAI_SQLITE3_BUSY_TIMEOUT_MS);

	/*
	 * It's written every few seconds for each busy machine, and losing
	 * the last of it to a power cut costs nothing that matters: WAL
	 * without a sync for every commit keeps that cheap, and lets it be
	 * read while it's written
	 */
	sai_sqlite3_statement(vhd->pdb_samples, "PRAGMA journal_mode=WAL;",
			      "set WAL");
	sai_sqlite3_statement(vhd->pdb_samples, "PRAGMA synchronous=NORMAL;",
			      "set synchronous");

	if (lws_struct_sq3_create_table(vhd->pdb_samples,
					lsm_schema_sq3_map_sample) ||
	    lws_struct_sq3_create_table(vhd->pdb_samples,
					lsm_schema_sq3_map_step_sample)) {
		lwsl_err("%s: failed to create the samples tables\n", __func__);
		goto bail;
	}

	/* a machine over a span of time, eg, an event's time on it */

	sai_sqlite3_statement(vhd->pdb_samples,
			      "CREATE INDEX IF NOT EXISTS samples_hw "
			      "ON samples (hardware, unix_ms)",
			      "create samples index");
	sai_sqlite3_statement(vhd->pdb_samples,
			      "CREATE INDEX IF NOT EXISTS step_samples_hw "
			      "ON step_samples (hardware, unix_ms)",
			      "create step_samples hardware index");

	/* a step's shape */

	sai_sqlite3_statement(vhd->pdb_samples,
			      "CREATE INDEX IF NOT EXISTS step_samples_task "
			      "ON step_samples (task_uuid, step, unix_ms)",
			      "create step_samples task index");

	/* and by time alone, which is how the old ones are cleared out */

	sai_sqlite3_statement(vhd->pdb_samples,
			      "CREATE INDEX IF NOT EXISTS samples_t "
			      "ON samples (unix_ms)", "create samples time index");
	sai_sqlite3_statement(vhd->pdb_samples,
			      "CREATE INDEX IF NOT EXISTS step_samples_t "
			      "ON step_samples (unix_ms)",
			      "create step_samples time index");

	lws_sul_schedule(vhd->context, 0, &vhd->sul_samples_prune,
			 sais_samples_prune_cb, 10 * LWS_US_PER_SEC);

	return 0;

bail:
	sqlite3_close(vhd->pdb_samples);
	vhd->pdb_samples = NULL;

	return 1;
}

void
sais_samples_destroy(struct vhd *vhd)
{
	lws_sul_cancel(&vhd->sul_samples_prune);

	if (vhd->pdb_samples) {
		sqlite3_close(vhd->pdb_samples);
		vhd->pdb_samples = NULL;
	}
}

/* a share x1000 a builder gave, as one */

static int
sais_samples_share(int x1000)
{
	if (x1000 < 0)
		return 0;

	return x1000 > 1000 ? 1000 : x1000;
}

/*
 * A builder sent a sample on its main link.  What it says is the builder's
 * word, and a builder isn't trusted with more than its own rows: which machine
 * it is and when it was are ours, from the platforms the link registered and
 * our clock, and what doesn't look like a sample isn't kept.  The strings go
 * to sqlite as bound parameters.
 */

void
sais_sample_arrived(struct vhd *vhd, struct pss *pss, sai_sample_t *sample)
{
	lws_usec_t now = lws_now_usecs();
	const char *hardware = NULL;
	lws_dll2_owner_t o, os;
	char *err = NULL;
	size_t n;

	if (!pss->plats_seen || sais_samples_db_init(vhd) || !vhd->pdb_samples)
		return;

	if (pss->us_last_sample &&
	    now - pss->us_last_sample < SAIS_SAMPLES_MIN_GAP_US)
		return;
	pss->us_last_sample = now;

	/* the machine is the one the link's platforms said they run on */

	lws_start_foreach_dll(struct lws_dll2 *, p,
			      vhd->server.builder_owner.head) {
		sai_plat_t *sp = lws_container_of(p, sai_plat_t, sai_plat_list);

		if (sp->wsi == pss->wsi && sp->hardware[0]) {
			hardware = sp->hardware;
			break;
		}
	} lws_end_foreach_dll(p);

	if (!hardware)
		return;

	if (sample->ms <= 0 || sample->ms > SAIS_SAMPLES_MAX_MS ||
	    sample->cores <= 0 || sample->running < 0 || sample->parallel < 0)
		return;

	sample->unix_ms		= sais_utc_us() / 1000;
	sample->busy_x1000	= sais_samples_share(sample->busy_x1000);
	sample->iowait_x1000	= sais_samples_share(sample->iowait_x1000);
	sample->steal_x1000	= sais_samples_share(sample->steal_x1000);
	lws_strncpy(sample->hardware, hardware, sizeof(sample->hardware));

	lws_dll2_owner_clear(&os);
	lws_start_foreach_dll_safe(struct lws_dll2 *, p, p1,
				   sample->steps.head) {
		sai_step_sample_t *ss = lws_container_of(p, sai_step_sample_t,
							 list);

		lws_dll2_remove(&ss->list);

		/* a task uuid is 64 hex chars */

		for (n = 0; n < sizeof(ss->task_uuid) - 1; n++)
			if (!((ss->task_uuid[n] >= '0' &&
			       ss->task_uuid[n] <= '9') ||
			      (ss->task_uuid[n] >= 'a' &&
			       ss->task_uuid[n] <= 'f') ||
			      (ss->task_uuid[n] >= 'A' &&
			       ss->task_uuid[n] <= 'F')))
				break;

		if (n != sizeof(ss->task_uuid) - 1 || ss->task_uuid[n] ||
		    ss->step <= 0 || ss->parallel <= 0 || ss->ms < 0 ||
		    ss->ms > SAIS_SAMPLES_MAX_MS ||
		    os.count >= SAI_SAMPLE_MAX_STEPS)
			continue;

		ss->unix_ms = sample->unix_ms;
		lws_strncpy(ss->hardware, hardware, sizeof(ss->hardware));
		lws_dll2_add_tail(&ss->list, &os);
	} lws_end_foreach_dll_safe(p, p1);

	lws_dll2_owner_clear(&o);
	lws_dll2_clear(&sample->list);
	lws_dll2_add_tail(&sample->list, &o);

	/* the machine's row and its steps' go in together */

	sqlite3_exec(vhd->pdb_samples, "BEGIN TRANSACTION", NULL, NULL, &err);
	if (err) {
		sqlite3_free(err);
		err = NULL;
	}

	if (lws_struct_sq3_serialize(vhd->pdb_samples,
				     lsm_schema_sq3_map_sample, &o, 0) < 0 ||
	    (os.count &&
	     lws_struct_sq3_serialize(vhd->pdb_samples,
				      lsm_schema_sq3_map_step_sample,
				      &os, 0) < 0))
		lwsl_warn("%s: unable to store a sample from %s\n", __func__,
			  hardware);

	sqlite3_exec(vhd->pdb_samples, "END TRANSACTION", NULL, NULL, &err);
	if (err)
		sqlite3_free(err);

	/* the objects are in the caller's lwsac, the lists are ours */

	lws_dll2_remove(&sample->list);
}
