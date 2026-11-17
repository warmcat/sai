/*
 * Sai builder - what the machine and its running steps are doing
 *
 * Copyright (C) 2026 Andy Green <andy@warmcat.com>
 *
 * This file is part of Sai.
 *
 * Sai is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * Sai is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see
 * <http://www.gnu.org/licenses/>.
 *
 * While any step is running here, every SAIB_SAMPLE_US each server with a
 * step of its own running is sent a sai_sample_t: what the machine counted
 * over the interval, and what each of that server's steps did in it.  Nothing
 * is sent while nothing runs, the machine isn't doing anything for sai then.
 *
 * The machine's part is how its cpu time was spent, and on Linux how long
 * things were stalled for want of cpu, io and memory (/proc/pressure, "PSI").
 * The cpu time is from /proc/stat on Linux, the kernel's kern.cp_time on the
 * BSDs, host_statistics() on macOS and GetSystemTimes() on Windows.
 * It's the whole machine, so it includes what isn't sai's, which is the point:
 * it's what was left for the steps to use.
 *
 * A step's part is read from its cgroup, see lws_spawn_get_cgroup_path(), so
 * only on Linux: the cpu time everything in it used, the same stall times for
 * just its processes, its disk io and its memory.  A step that used a tenth
 * of the cpu time it could have while its io stall time was the whole
 * interval was waiting for the disk; one that had cpu stall time was ready to
 * use cores it didn't get.  Elsewhere the step is still listed, so the server
 * knows what was running, but with nothing measured.
 *
 * What the kernel keeps are running totals, so what's sent is the difference
 * from the last time.  A step's cgroup is made for it, so its totals start
 * from 0 with it and its first sample is whatever it has done so far.
 */

#include <libwebsockets.h>
#include "b-private.h"

#if defined(__APPLE__)
#include <mach/mach_host.h>
#endif

#if defined(__FreeBSD__)
#include <sys/types.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#elif defined(__NetBSD__) || defined(__OpenBSD__)
#include <sys/param.h>
#include <sys/sched.h>
#include <sys/sysctl.h>
#endif

#if defined(WIN32)
#include <windows.h>
#else
#include <unistd.h>
#include <fcntl.h>
#endif

#if defined(__linux__)

/*
 * The whole of a small /proc or cgroup file, NUL-terminated: these are made
 * as they are read and must be taken in one go.  Returns its length, or -1.
 */

static int
saib_sample_read(const char *path, char *buf, size_t len)
{
	ssize_t n;
	int fd;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;

	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -1;

	buf[n] = '\0';

	return (int)n;
}

/* the unsigned decimal at p: returns what follows it, or NULL if none there */

static const char *
saib_sample_u64(const char *p, uint64_t *v)
{
	uint64_t u = 0;

	if (*p < '0' || *p > '9')
		return NULL;

	while (*p >= '0' && *p <= '9') {
		if (u > (UINT64_MAX - 9) / 10)
			return NULL; /* nothing here is that big */
		u = (u * 10) + (uint64_t)(*p++ - '0');
	}

	*v = u;

	return p;
}

/*
 * Adds up the number after key in each line of buf that starts with line,
 * either of which may be "": the kernel's "name value" files (line "name ",
 * no key), its "some avg10=0.00 ... total=123" pressure files (line "some ",
 * key "total="), and io.stat's line per device of "rbytes=1 wbytes=2 ..."
 * (no line, key "rbytes=").  A key has to start the line or follow a space,
 * so it isn't found as the end of a longer one.  Returns 0 if it found any.
 */

static int
saib_sample_field(const char *buf, const char *line, const char *key,
		  uint64_t *v)
{
	size_t ll = strlen(line), kl = strlen(key);
	const char *p = buf, *e, *q;
	uint64_t u, sum = 0;
	int found = 0;

	while (*p) {
		e = strchr(p, '\n');
		if (!e)
			e = p + strlen(p);

		if ((size_t)(e - p) >= ll && !strncmp(p, line, ll)) {
			q = p + ll;

			while (kl && q + kl <= e &&
			       (strncmp(q, key, kl) ||
				(q != p && q[-1] != ' ')))
				q++;

			if (q + kl <= e && saib_sample_u64(q + kl, &u)) {
				sum += u;
				found = 1;
			}
		}

		p = *e ? e + 1 : e;
	}

	if (!found)
		return 1;

	*v = sum;

	return 0;
}

/* the same for the file at dir/name, 0 if it was there and said */

static int
saib_sample_file_field(const char *dir, const char *name, const char *line,
		       const char *key, uint64_t *v)
{
	char path[384], buf[4096];

	lws_snprintf(path, sizeof(path), "%s/%s", dir, name);
	if (saib_sample_read(path, buf, sizeof(buf)) < 0)
		return 1;

	return saib_sample_field(buf, line, key, v);
}

static void
saib_sample_machine(saib_machine_ctr_t *c)
{
	/* user nice system idle iowait irq softirq steal */
	uint64_t t[8];
	char buf[512];
	const char *p;
	int n = 0;

	memset(c, 0, sizeof(*c));

	/*
	 * The first line of /proc/stat is all the cores together, in ticks:
	 * "cpu  1234 0 567 89012 34 0 5 0 0 0".  Only how the ticks divide up
	 * is used, so how long one is doesn't matter.
	 */

	memset(t, 0, sizeof(t));
	if (saib_sample_read("/proc/stat", buf, sizeof(buf)) > 4 &&
	    !strncmp(buf, "cpu ", 4)) {
		p = buf + 4;
		while (n < (int)LWS_ARRAY_SIZE(t)) {
			while (*p == ' ')
				p++;
			p = saib_sample_u64(p, &t[n]);
			if (!p)
				break;
			n++;
		}
	}

	if (n >= 4) {
		c->busy		= t[0] + t[1] + t[2] + t[5] + t[6];
		c->iowait	= t[4];
		c->steal	= t[7];
		c->total	= c->busy + c->iowait + c->steal + t[3];
		c->have		|= SAI_SAMPLE_HAVE_CPU;
	}

	/* kernels without CONFIG_PSI, or booted with psi=0, don't have these */

	if (!saib_sample_file_field("/proc/pressure", "cpu", "some ", "total=",
				    &c->cpu_stall_us)) {
		c->have |= SAI_SAMPLE_HAVE_STALL;
		saib_sample_file_field("/proc/pressure", "io", "some ",
				       "total=", &c->io_stall_us);
		saib_sample_file_field("/proc/pressure", "io", "full ",
				       "total=", &c->io_full_us);
		saib_sample_file_field("/proc/pressure", "memory", "some ",
				       "total=", &c->mem_stall_us);
		saib_sample_file_field("/proc/pressure", "memory", "full ",
				       "total=", &c->mem_full_us);
	}
}

/*
 * What the step's cgroup has counted since the step started: c's counts are
 * running totals here, and its mem_bytes what it's charged with now.
 */

static void
saib_sample_step(struct sai_nspawn *ns, sai_step_sample_t *c)
{
	const char *dir = lws_spawn_get_cgroup_path(ns->op->lsp);
	char path[384], buf[4096];

	if (!dir)
		/* it couldn't be given a cgroup */
		return;

	if (!saib_sample_file_field(dir, "cpu.stat", "usage_usec ", "",
				    &c->cpu_us))
		c->have |= SAI_SAMPLE_HAVE_CPU;

	/*
	 * A cgroup has its own pressure files when the kernel has PSI and
	 * wasn't booted with cgroup_disable=pressure.  A threaded cgroup,
	 * which is what the step gets when the builder couldn't make it a
	 * domain one, has only its cpu counted.
	 */

	if (!saib_sample_file_field(dir, "cpu.pressure", "some ", "total=",
				    &c->cpu_stall_us)) {
		c->have |= SAI_SAMPLE_HAVE_STALL;
		saib_sample_file_field(dir, "io.pressure", "some ", "total=",
				       &c->io_stall_us);
		saib_sample_file_field(dir, "memory.pressure", "some ",
				       "total=", &c->mem_stall_us);
	}

	/*
	 * io.stat has a line for each device the step has used, so it's
	 * empty until it has used one: being there at all is what says its
	 * io is counted
	 */

	lws_snprintf(path, sizeof(path), "%s/io.stat", dir);
	if (saib_sample_read(path, buf, sizeof(buf)) >= 0) {
		c->have |= SAI_SAMPLE_HAVE_IO;
		saib_sample_field(buf, "", "rbytes=", &c->rd_bytes);
		saib_sample_field(buf, "", "wbytes=", &c->wr_bytes);
	}

	if (!saib_sample_file_field(dir, "memory.current", "", "",
				    &c->mem_bytes))
		c->have |= SAI_SAMPLE_HAVE_MEM;
}

#else /* not linux */

static void
saib_sample_machine(saib_machine_ctr_t *c)
{
	memset(c, 0, sizeof(*c));

#if defined(__APPLE__)
	{
		mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
		host_cpu_load_info_data_t ci;

		if (host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO,
				    (host_info_t)&ci, &count) != KERN_SUCCESS)
			return;

		c->busy		= (uint64_t)ci.cpu_ticks[CPU_STATE_USER] +
				  (uint64_t)ci.cpu_ticks[CPU_STATE_SYSTEM] +
				  (uint64_t)ci.cpu_ticks[CPU_STATE_NICE];
		c->total	= c->busy +
				  (uint64_t)ci.cpu_ticks[CPU_STATE_IDLE];
		c->have		|= SAI_SAMPLE_HAVE_CPU;
	}
#elif defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
	{
		/*
		 * All the cores together, in ticks, by what they were doing.
		 * FreeBSD and OpenBSD keep them as longs, NetBSD as 64-bit;
		 * OpenBSD also has CP_SPIN, time spent spinning on a lock,
		 * which is busy as much as CP_SYS is.
		 */
#if defined(__NetBSD__)
		uint64_t t[CPUSTATES];
#else
		long t[CPUSTATES];
#endif
		size_t len = sizeof(t);
#if defined(__OpenBSD__)
		int mib[2] = { CTL_KERN, KERN_CPTIME };

		if (sysctl(mib, 2, t, &len, NULL, 0) || len != sizeof(t))
			return;
#else
		if (sysctlbyname("kern.cp_time", t, &len, NULL, 0) ||
		    len != sizeof(t))
			return;
#endif

		c->busy		= (uint64_t)t[CP_USER] + (uint64_t)t[CP_NICE] +
				  (uint64_t)t[CP_SYS] + (uint64_t)t[CP_INTR];
#if defined(CP_SPIN)
		c->busy		+= (uint64_t)t[CP_SPIN];
#endif
		c->total	= c->busy + (uint64_t)t[CP_IDLE];
		c->have		|= SAI_SAMPLE_HAVE_CPU;
	}
#elif defined(WIN32)
	{
		ULARGE_INTEGER idle, kernel, user;

		if (!GetSystemTimes((FILETIME *)&idle, (FILETIME *)&kernel,
				    (FILETIME *)&user))
			return;

		/* the kernel time includes the idle time */

		c->total	= kernel.QuadPart + user.QuadPart;
		if (c->total < idle.QuadPart)
			return;
		c->busy		= c->total - idle.QuadPart;
		c->have		|= SAI_SAMPLE_HAVE_CPU;
	}
#endif
}

static void
saib_sample_step(struct sai_nspawn *ns, sai_step_sample_t *c)
{
	/* nothing here counts what a step's processes do while they run */
}

#endif

/* a - b for running totals, 0 if it went backwards */

static uint64_t
saib_sample_delta(uint64_t a, uint64_t b)
{
	return a > b ? a - b : 0;
}

/*
 * How much of tot, the rise in all the cores' time, the rise in one of its
 * parts was, x1000.  A part can't be more than all of it, but they are the
 * kernel's counts read one after another, and steal in particular has been
 * seen to go backwards.
 */

static int
saib_sample_share(uint64_t a, uint64_t b, uint64_t tot)
{
	uint64_t d = saib_sample_delta(a, b);

	if (d > tot)
		d = tot;

	return (int)((d * 1000) / tot);
}

/* is a step running in it */

static int
saib_sample_ns_running(const struct sai_nspawn *ns)
{
	return ns->task && ns->op && ns->op->lsp && !ns->reap_cb_called;
}

static void
saib_sample_cb(lws_sorted_usec_list_t *sul)
{
	lws_usec_t now = lws_now_usecs(), dt = now - builder.sample_us;
	int running = 0, parallel = 0;
	saib_machine_ctr_t mc, *ml = &builder.sample_last;
	sai_sample_t tmpl;

	/* the machine, once, whoever is to be told */

	saib_sample_machine(&mc);

	memset(&tmpl, 0, sizeof(tmpl));
	tmpl.ms			= (int)(dt / 1000);
	tmpl.cores		= saib_get_cpu_count();
	tmpl.mem_avail_kib	= saib_get_free_ram_kib();
	tmpl.mem_total_kib	= saib_get_total_ram_kib();
	if (tmpl.mem_total_kib)
		tmpl.have	|= SAI_SAMPLE_HAVE_MEM;

	if ((mc.have & ml->have & SAI_SAMPLE_HAVE_CPU) &&
	    mc.total > ml->total) {
		uint64_t tot = mc.total - ml->total;

		tmpl.busy_x1000		= saib_sample_share(mc.busy,
							    ml->busy, tot);
		tmpl.iowait_x1000	= saib_sample_share(mc.iowait,
							    ml->iowait, tot);
		tmpl.steal_x1000	= saib_sample_share(mc.steal,
							    ml->steal, tot);
		tmpl.have		|= SAI_SAMPLE_HAVE_CPU;
	}

	if (mc.have & ml->have & SAI_SAMPLE_HAVE_STALL) {
		tmpl.cpu_stall_us = saib_sample_delta(mc.cpu_stall_us,
						      ml->cpu_stall_us);
		tmpl.io_stall_us  = saib_sample_delta(mc.io_stall_us,
						      ml->io_stall_us);
		tmpl.io_full_us	  = saib_sample_delta(mc.io_full_us,
						      ml->io_full_us);
		tmpl.mem_stall_us = saib_sample_delta(mc.mem_stall_us,
						      ml->mem_stall_us);
		tmpl.mem_full_us  = saib_sample_delta(mc.mem_full_us,
						      ml->mem_full_us);
		tmpl.have	  |= SAI_SAMPLE_HAVE_STALL;
	}

	*ml			= mc;
	builder.sample_us	= now;

	/* what's running here at all, whichever server it's for */

	lws_start_foreach_dll(struct lws_dll2 *, p,
			      builder.sai_plat_owner.head) {
		sai_plat_t *sp = lws_container_of(p, sai_plat_t, sai_plat_list);

		lws_start_foreach_dll(struct lws_dll2 *, q,
				      sp->nspawn_owner.head) {
			struct sai_nspawn *ns = lws_container_of(q,
						struct sai_nspawn, list);

			if (!saib_sample_ns_running(ns))
				continue;

			running++;
			parallel += ns->task->parallel > 0 ?
						ns->task->parallel : 1;
		} lws_end_foreach_dll(q);
	} lws_end_foreach_dll(p);

	if (!running)
		/*
		 * The last step has gone.  Its totals are in its metrics, and
		 * the machine is no longer doing anything for us: the next
		 * step to start starts the sampling again.
		 */
		return;

	tmpl.running	= running;
	tmpl.parallel	= parallel;

	/* each server hears about the machine and its own steps */

	lws_start_foreach_dll(struct lws_dll2 *, s,
			      builder.sai_plat_server_owner.head) {
		struct sai_plat_server *spm = lws_container_of(s,
						struct sai_plat_server, list);
		struct lwsac *ac = NULL;
		sai_sample_t sample = tmpl;

		lws_dll2_owner_clear(&sample.steps);

		lws_start_foreach_dll(struct lws_dll2 *, p,
				      builder.sai_plat_owner.head) {
			sai_plat_t *sp = lws_container_of(p, sai_plat_t,
							  sai_plat_list);

			lws_start_foreach_dll(struct lws_dll2 *, q,
					      sp->nspawn_owner.head) {
				struct sai_nspawn *ns = lws_container_of(q,
						struct sai_nspawn, list);
				sai_step_sample_t now_ss, *ss,
						  *last = &ns->sample_last;

				if (ns->spm != spm ||
				    !saib_sample_ns_running(ns))
					continue;

				/*
				 * Its totals are read even if nobody is to be
				 * told, so the next sample that is sent is of
				 * its interval alone
				 */
				memset(&now_ss, 0, sizeof(now_ss));
				saib_sample_step(ns, &now_ss);

				ss = NULL;
				if (spm->samples_wanted && spm->ss &&
				    sample.steps.count < SAI_SAMPLE_MAX_STEPS)
					ss = lwsac_use_zero(&ac, sizeof(*ss),
							    2048);
				if (ss) {
					lws_strncpy(ss->task_uuid,
						    ns->task->uuid,
						    sizeof(ss->task_uuid));
					ss->step	= ns->task->build_step + 1;
					ss->parallel	= ns->task->parallel > 0 ?
							  ns->task->parallel : 1;
					ss->ms		= (int)((now -
							   ns->sample_us) / 1000);
					ss->have	= now_ss.have;
					ss->cpu_us	= saib_sample_delta(
						now_ss.cpu_us, last->cpu_us);
					ss->cpu_stall_us = saib_sample_delta(
						now_ss.cpu_stall_us,
						last->cpu_stall_us);
					ss->io_stall_us	= saib_sample_delta(
						now_ss.io_stall_us,
						last->io_stall_us);
					ss->mem_stall_us = saib_sample_delta(
						now_ss.mem_stall_us,
						last->mem_stall_us);
					ss->rd_bytes	= saib_sample_delta(
						now_ss.rd_bytes, last->rd_bytes);
					ss->wr_bytes	= saib_sample_delta(
						now_ss.wr_bytes, last->wr_bytes);
					ss->mem_bytes	= now_ss.mem_bytes;

					lws_dll2_add_tail(&ss->list,
							  &sample.steps);
				}

				*last		= now_ss;
				ns->sample_us	= now;
			} lws_end_foreach_dll(q);
		} lws_end_foreach_dll(p);

		/*
		 * Not being able to send one is nothing to do anything about:
		 * the helper has already said so, and the next is on its way
		 */
		if (sample.steps.count)
			saib_srv_queue_json_fragments_helper(spm->ss,
				lsm_schema_json_sample,
				LWS_ARRAY_SIZE(lsm_schema_json_sample),
				&sample);

		lwsac_free(&ac);
	} lws_end_foreach_dll(s);

	lws_sul_schedule(builder.context, 0, &builder.sul_sample,
			 saib_sample_cb, SAIB_SAMPLE_US);
}

/*
 * Called as a step is about to be spawned in ns.  Its cgroup's totals start
 * from 0 with it; and if nothing was running, so nothing was being sampled,
 * the machine's are noted so the first sample is of the time since now.
 */

void
saib_sample_step_starting(struct sai_nspawn *ns)
{
	memset(&ns->sample_last, 0, sizeof(ns->sample_last));
	ns->sample_us = lws_now_usecs();

	if (lws_dll2_is_detached(&builder.sul_sample.list)) {
		saib_sample_machine(&builder.sample_last);
		builder.sample_us = ns->sample_us;
		lws_sul_schedule(builder.context, 0, &builder.sul_sample,
				 saib_sample_cb, SAIB_SAMPLE_US);
	}
}

void
saib_sample_destroy(void)
{
	lws_sul_cancel(&builder.sul_sample);
}
