/*
 * Sai web - ./src/web/w-occupancy.c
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
 * Occupancy: how much of each machine an event kept busy while it had work
 * there, see "What's sampled while steps run" in READMEs/README-planner.md.
 *
 * sai-server keeps what the builders sample every few seconds while steps run
 * in <database>-samples.sqlite3.  A browser showing an event asks us how busy
 * the machines that built it were, and we answer from that db, read-only: for
 * each machine one of the event's steps was sampled on, from the first of
 * those samples to the last, the share of its cores that were busy, in slices
 * of time that are the same for every machine so they line up.
 *
 * A builder samples only while it has a step running, so a slice with no
 * sample is one the machine had nothing of ours to do in: it counts as idle,
 * which is the point, time a machine sat waiting between the event's steps is
 * what this is for finding.  The busy share is the whole machine's, whatever
 * was running on it, another event's steps included.
 *
 * An event isn't always being built: a newer push to its branch goes first on
 * every platform, so an older event can sit with nothing running anywhere
 * until that's done, and it can be built in more than one go, some of it, then
 * hours later the rest, when what stopped it was fixed or somebody asked for
 * it again.  None of that is time this event kept a machine waiting, and
 * drawn to scale it squashes everything else into slivers.  So a stretch of
 * SAIW_OCC_CUT_MS or more in which none of the event's steps was sampled on
 * any machine is cut out: what follows it is placed straight after what came
 * before it, machines' spans and busy shares don't count it, and the answer
 * says where the cuts are and how long each was so they can be shown.  Time
 * a machine sat idle while the event had steps running elsewhere is never
 * cut, that's what this is for finding.
 *
 * Nothing is kept between requests: the samples are indexed by task and by
 * machine and time, an answer is a few dozen short reads.
 */

#include <libwebsockets.h>
#include <string.h>

#include "w-private.h"

/* the most machines an answer describes */
#define SAIW_OCC_MACHINES		64
/* the most slices of time an answer has */
#define SAIW_OCC_SLICES			240
/* builders sample this often, a slice is a multiple of it */
#define SAIW_OCC_SAMPLE_MS		5000
/*
 * nothing of the event's sampled anywhere for this long is cut out: a few
 * samples, so the gap between one of its steps and the next isn't
 */
#define SAIW_OCC_CUT_MS			(3 * 60 * 1000)
/* the most cuts an answer has, the longest ones */
#define SAIW_OCC_CUTS			64
/* how finely we look for them, a gap of two of these always shows */
#define SAIW_OCC_CUT_BUCKET_MS		60000

typedef struct saiw_occ_machine {
	char			hw[96];
	int64_t			first_ms;	/* start of its first sample */
	int64_t			last_ms;	/* end of its last */
} saiw_occ_machine_t;

typedef struct saiw_occ_cut {
	int64_t			from_ms;	/* end of the last sample before */
	int64_t			to_ms;		/* start of the first after */
} saiw_occ_cut_t;

static int
saiw_occupancy_db(struct vhd *vhd)
{
	char path[256];

	if (vhd->pdb_samples)
		return 0;

	if (!vhd->sqlite3_path_lhs)
		return 1;

	/* where sai-server keeps them, see s-samples.c */
	lws_snprintf(path, sizeof(path), "%s-samples.sqlite3",
		     vhd->sqlite3_path_lhs);

	if (sqlite3_open_v2(path, &vhd->pdb_samples, SQLITE_OPEN_READONLY,
			    NULL) != SQLITE_OK) {
		/* a server from before it kept samples doesn't have one */
		if (vhd->pdb_samples)
			sqlite3_close(vhd->pdb_samples);
		vhd->pdb_samples = NULL;

		return 1;
	}

	sqlite3_busy_timeout(vhd->pdb_samples, SAI_SQLITE3_BUSY_TIMEOUT_MS);

	return 0;
}

void
saiw_occupancy_destroy(struct vhd *vhd)
{
	if (!vhd->pdb_samples)
		return;

	sqlite3_close(vhd->pdb_samples);
	vhd->pdb_samples = NULL;
}

/*
 * The machines the event's steps were sampled on, and from when to when on
 * each.  A task's uuid starts with its event's, so the event's are a range of
 * the task index.  Returns how many, or -1.
 */

static int
saiw_occupancy_machines(struct vhd *vhd, const char *event_uuid,
			saiw_occ_machine_t *m)
{
	sqlite3_stmt *sm;
	char end[34];
	int n = 0;

	if (sqlite3_prepare_v2(vhd->pdb_samples,
			"SELECT hardware, min(unix_ms - ms), max(unix_ms) "
			"FROM step_samples WHERE task_uuid >= ?1 AND "
			"task_uuid < ?2 GROUP BY hardware ORDER BY hardware "
			"LIMIT ?3", -1, &sm, NULL) != SQLITE_OK) {
		lwsl_notice("%s: %s\n", __func__,
			    sqlite3_errmsg(vhd->pdb_samples));
		return -1;
	}

	/* uuids are hex, anything starting with the event's sorts under this */
	lws_snprintf(end, sizeof(end), "%sg", event_uuid);

	sqlite3_bind_text(sm, 1, event_uuid, -1, SQLITE_STATIC);
	sqlite3_bind_text(sm, 2, end, -1, SQLITE_STATIC);
	sqlite3_bind_int(sm, 3, SAIW_OCC_MACHINES);

	while (n < SAIW_OCC_MACHINES && sqlite3_step(sm) == SQLITE_ROW) {
		const unsigned char *hw = sqlite3_column_text(sm, 0);

		if (!hw || !hw[0])
			continue;

		lws_strncpy(m[n].hw, (const char *)hw, sizeof(m[n].hw));
		m[n].first_ms	= sqlite3_column_int64(sm, 1);
		m[n].last_ms	= sqlite3_column_int64(sm, 2);
		if (m[n].last_ms > m[n].first_ms)
			n++;
	}

	sqlite3_finalize(sm);

	return n;
}

/*
 * The stretches of SAIW_OCC_CUT_MS or more that none of the event's steps was
 * sampled in on any machine, in time order; if there are more than c has room
 * for, the longest.  Returns how many.
 *
 * The event's samples are looked at a minute at a time, so it's as many rows
 * as minutes it had something running in.
 */

static int
saiw_occupancy_cuts(struct vhd *vhd, const char *event_uuid, saiw_occ_cut_t *c)
{
	int64_t prev_end = 0;
	sqlite3_stmt *sm;
	char end[34];
	int n = 0, i, least;

	if (sqlite3_prepare_v2(vhd->pdb_samples,
			"SELECT unix_ms / ?3 AS b, min(unix_ms - ms), "
			"max(unix_ms) FROM step_samples WHERE task_uuid >= ?1 "
			"AND task_uuid < ?2 GROUP BY b ORDER BY b", -1, &sm,
			NULL) != SQLITE_OK) {
		lwsl_notice("%s: %s\n", __func__,
			    sqlite3_errmsg(vhd->pdb_samples));
		return 0;
	}

	lws_snprintf(end, sizeof(end), "%sg", event_uuid);

	sqlite3_bind_text(sm, 1, event_uuid, -1, SQLITE_STATIC);
	sqlite3_bind_text(sm, 2, end, -1, SQLITE_STATIC);
	sqlite3_bind_int(sm, 3, SAIW_OCC_CUT_BUCKET_MS);

	while (sqlite3_step(sm) == SQLITE_ROW) {
		int64_t first = sqlite3_column_int64(sm, 1),
			last = sqlite3_column_int64(sm, 2);

		if (prev_end && first - prev_end >= SAIW_OCC_CUT_MS) {
			if (n == SAIW_OCC_CUTS) {
				/* it can only have the place of a shorter one */
				least = 0;
				for (i = 1; i < n; i++)
					if (c[i].to_ms - c[i].from_ms <
					    c[least].to_ms - c[least].from_ms)
						least = i;

				if (first - prev_end > c[least].to_ms -
						       c[least].from_ms) {
					memmove(&c[least], &c[least + 1],
						sizeof(*c) * (size_t)
							(n - least - 1));
					n--;
				}
			}

			if (n < SAIW_OCC_CUTS) {
				c[n].from_ms	= prev_end;
				c[n].to_ms	= first;
				n++;
			}
		}

		if (last > prev_end)
			prev_end = last;
	}

	sqlite3_finalize(sm);

	return n;
}

/* how much is cut out before t, which is never inside a cut */

static int64_t
saiw_occupancy_cut_before(const saiw_occ_cut_t *c, int ncuts, int64_t t)
{
	int64_t ms = 0;
	int n;

	for (n = 0; n < ncuts && c[n].to_ms <= t; n++)
		ms += c[n].to_ms - c[n].from_ms;

	return ms;
}

/*
 * One machine's part of the answer, appended at p: its cores, how busy it was
 * over its whole span x1000, and for each slice from its first to its last
 * the percentage of its cores that were busy, "b", and the most steps it had
 * running, "r".  Slices are counted from t0, "k" is its first.  All of it is
 * in time with the cuts taken out: the machine's samples either side of a cut
 * are next to each other, and its span is that much shorter.
 *
 * A slice's busy share is the busy time sampled in it over the slice's whole
 * length, so one that's only partly covered by samples is as idle as the
 * part that isn't.
 *
 * A sample without SAI_SAMPLE_HAVE_CPU is from a machine that couldn't say
 * how busy it was, so its 0 means nothing: its time is left out of what the
 * busy time is shared over, and a slice with only those in it is -1, not
 * measured.  If none of the machine's samples could say, its busy_x1000 is
 * -1 too.
 */

static int
saiw_occupancy_machine(struct vhd *vhd, const saiw_occ_machine_t *m,
		       const saiw_occ_cut_t *c, int ncuts, int64_t t0,
		       int64_t slice_ms, char **pp, char *end, char first)
{
	/* its ends, with what's cut out before each gone */
	int64_t c0 = m->first_ms - saiw_occupancy_cut_before(c, ncuts,
							      m->first_ms),
		c1 = m->last_ms - saiw_occupancy_cut_before(c, ncuts,
							     m->last_ms),
		busy_slice[SAIW_OCC_SLICES], have_slice[SAIW_OCC_SLICES],
		nm_slice[SAIW_OCC_SLICES], busy_ms = 0, have_ms = 0,
		nm_ms = 0, cut = 0, d;
	/* as its samples are filed below, by their middles */
	int k0 = (int)((c0 + (SAIW_OCC_SAMPLE_MS / 2) - t0) / slice_ms),
	    k1 = (int)((c1 - (SAIW_OCC_SAMPLE_MS / 2) - t0) / slice_ms),
	    k, n, cores = 0;
	uint8_t run[SAIW_OCC_SLICES];
	sqlite3_stmt *sm;
	char *p = *pp;
	char esc[200];

	if (c1 <= c0 || k0 < 0 || k1 < k0 || k1 >= SAIW_OCC_SLICES)
		return 1;

	memset(busy_slice, 0, sizeof(busy_slice));
	memset(have_slice, 0, sizeof(have_slice));
	memset(nm_slice, 0, sizeof(nm_slice));
	memset(run, 0, sizeof(run));

	/*
	 * A sample covers the ms before its time; it's filed in the slice
	 * its middle is in
	 */
	if (sqlite3_prepare_v2(vhd->pdb_samples,
			"SELECT (unix_ms - ms / 2 - ?1) / ?2 AS k, "
			"sum(CASE WHEN have & ?6 THEN busy_x1000 * ms "
				"ELSE 0 END), max(running), max(cores), "
			"sum(CASE WHEN have & ?6 THEN ms ELSE 0 END), "
			"sum(CASE WHEN have & ?6 THEN 0 ELSE ms END) "
			"FROM samples WHERE hardware = ?3 AND unix_ms > ?4 "
			"AND unix_ms <= ?5 GROUP BY k", -1, &sm, NULL) !=
								SQLITE_OK) {
		lwsl_notice("%s: %s\n", __func__,
			    sqlite3_errmsg(vhd->pdb_samples));
		return 1;
	}

	/*
	 * The stretches between the cuts, one at a time: each is placed by
	 * how much was cut before it.  The machine may have samples inside a
	 * cut, from another event's steps, those aren't looked at.  A slice
	 * a cut falls in has what's either side of it.
	 */
	for (n = 0; n <= ncuts; n++) {
		int64_t lo = n ? c[n - 1].to_ms : m->first_ms,
			hi = n < ncuts ? c[n].from_ms : m->last_ms;

		if (n)
			cut += c[n - 1].to_ms - c[n - 1].from_ms;
		if (lo < m->first_ms)
			lo = m->first_ms;
		if (hi > m->last_ms)
			hi = m->last_ms;
		if (hi <= lo)
			continue;

		sqlite3_reset(sm);
		sqlite3_bind_int64(sm, 1, t0 + cut);
		sqlite3_bind_int64(sm, 2, slice_ms);
		sqlite3_bind_text(sm, 3, m->hw, -1, SQLITE_STATIC);
		sqlite3_bind_int64(sm, 4, lo);
		sqlite3_bind_int64(sm, 5, hi);
		sqlite3_bind_int(sm, 6, SAI_SAMPLE_HAVE_CPU);

		while (sqlite3_step(sm) == SQLITE_ROW) {
			int64_t b = sqlite3_column_int64(sm, 1),
				hv = sqlite3_column_int64(sm, 4),
				nm = sqlite3_column_int64(sm, 5);
			int r = sqlite3_column_int(sm, 2),
			    cs = sqlite3_column_int(sm, 3);

			k = sqlite3_column_int(sm, 0);
			if (k < k0 || k > k1 || b < 0 || hv < 0 || nm < 0)
				continue;

			busy_ms += b / 1000;
			busy_slice[k] += b;
			have_ms += hv;
			have_slice[k] += hv;
			nm_ms += nm;
			nm_slice[k] += nm;
			r = r < 0 ? 0 : r > 255 ? 255 : r;
			if (r > run[k])
				run[k] = (uint8_t)r;
			if (cs > cores)
				cores = cs;
		}
	}

	sqlite3_finalize(sm);

	lws_json_purify(esc, m->hw, sizeof(esc), NULL);

	/*
	 * What the busy time is shared over: the span, less what no sample
	 * could say about, but never less than what they could
	 */
	d = (c1 - c0) - nm_ms;
	if (d < have_ms)
		d = have_ms;

	p += lws_snprintf(p, lws_ptr_diff_size_t(end, p),
			  "%s{\"hw\":\"%s\",\"cores\":%d,\"span_ms\":%lld,"
			  "\"busy_x1000\":%d,\"k\":%d,\"b\":[",
			  first ? "" : ",", esc, cores, (long long)(c1 - c0),
			  !have_ms && nm_ms ? -1 :
				(int)((busy_ms * 1000) / (d > 0 ? d : c1 - c0)),
			  k0);
	for (n = k0; n <= k1; n++) {
		int64_t pc = -1;

		d = slice_ms - nm_slice[n];
		if (d < have_slice[n])
			d = have_slice[n];
		if (have_slice[n] || !nm_slice[n])
			pc = busy_slice[n] / (d * 10);

		p += lws_snprintf(p, lws_ptr_diff_size_t(end, p), "%s%d",
				  n == k0 ? "" : ",", pc > 100 ? 100 : (int)pc);
	}
	p += lws_snprintf(p, lws_ptr_diff_size_t(end, p), "],\"r\":[");
	for (n = k0; n <= k1; n++)
		p += lws_snprintf(p, lws_ptr_diff_size_t(end, p), "%s%u",
				  n == k0 ? "" : ",", run[n]);
	p += lws_snprintf(p, lws_ptr_diff_size_t(end, p), "]}");

	*pp = p;

	return 0;
}

/*
 * com.warmcat.sai.occupancy: the browser is showing the event and wants to
 * know how busy it kept the machines that built it.  It gets an answer with
 * no machines when there's nothing sampled for it, so it knows that.
 *
 * t0_ms and t1_ms are when the first sample started and the last ended.
 * span_ms is how long that is with the cuts taken out, which is what the
 * slices divide up.  Each of "cuts" is how far into that span it is, "at_ms",
 * and how long was cut out there, "ms": the time at at_ms into the span is
 * t0_ms + at_ms + the ms of every cut at or before it.
 */

int
saiw_browser_send_occupancy(struct vhd *vhd, struct pss *pss,
			    const char *event_uuid)
{
	saiw_occ_machine_t *m = NULL;
	int64_t t0 = 0, t1 = 0, span = 0, slice_ms = SAIW_OCC_SAMPLE_MS;
	saiw_occ_cut_t cuts[SAIW_OCC_CUTS];
	char *buf = NULL, *p, *end;
	int n = 0, ncuts = 0, i, r = 1;
	size_t len;
	char first = 1;

	if (!saiw_occupancy_db(vhd)) {
		m = malloc(sizeof(*m) * SAIW_OCC_MACHINES);
		if (!m)
			return 1;

		n = saiw_occupancy_machines(vhd, event_uuid, m);
		if (n < 0)
			n = 0;
	}

	for (i = 0; i < n; i++) {
		if (!i || m[i].first_ms < t0)
			t0 = m[i].first_ms;
		if (!i || m[i].last_ms > t1)
			t1 = m[i].last_ms;
	}

	/* the shortest slice, in whole samples, that covers it in few enough */
	if (n) {
		ncuts = saiw_occupancy_cuts(vhd, event_uuid, cuts);
		span = t1 - t0 - saiw_occupancy_cut_before(cuts, ncuts, t1);
		while (span / slice_ms >= SAIW_OCC_SLICES)
			slice_ms += SAIW_OCC_SAMPLE_MS;
	}

	/* each slice is at most "100," twice, plus the machine's header */
	len = LWS_PRE + 256 + (SAIW_OCC_CUTS * 64) +
	      ((size_t)n * (512 + (SAIW_OCC_SLICES * 8)));
	buf = malloc(len);
	if (!buf)
		goto bail;

	p = buf + LWS_PRE;
	end = buf + len;

	p += lws_snprintf(p, lws_ptr_diff_size_t(end, p),
			  "{\"schema\":\"com.warmcat.sai.occupancy\","
			  "\"event_hash\":\"%s\",\"t0_ms\":%lld,"
			  "\"t1_ms\":%lld,\"span_ms\":%lld,"
			  "\"slice_ms\":%lld,\"cuts\":[",
			  event_uuid, (long long)t0, (long long)t1,
			  (long long)span, (long long)slice_ms);

	for (i = 0; i < ncuts; i++)
		p += lws_snprintf(p, lws_ptr_diff_size_t(end, p),
				  "%s{\"at_ms\":%lld,\"ms\":%lld}",
				  i ? "," : "",
				  (long long)(cuts[i].from_ms - t0 -
					saiw_occupancy_cut_before(cuts, i,
							cuts[i].from_ms)),
				  (long long)(cuts[i].to_ms - cuts[i].from_ms));

	p += lws_snprintf(p, lws_ptr_diff_size_t(end, p), "],\"machines\":[");

	for (i = 0; i < n; i++)
		if (!saiw_occupancy_machine(vhd, &m[i], cuts, ncuts, t0,
					    slice_ms, &p, end, first))
			first = 0;

	p += lws_snprintf(p, lws_ptr_diff_size_t(end, p), "]}");

	r = saiw_ws_browser_queue_REQUIRES_LWS_PRE(pss, buf + LWS_PRE,
			lws_ptr_diff_size_t(p, buf + LWS_PRE),
			lws_write_ws_flags(LWS_WRITE_TEXT, 1, 1));

bail:
	free(buf);
	free(m);

	return r;
}
