/*
 * sai-virt - src/virt/v-mem.c
 *
 * Copyright (C) 2019 - 2026 Andy Green <andy@warmcat.com>
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation:
 *  version 2.1 of the License.
 *
 * Whether the host has the memory for another VM, see "Memory" in
 * READMEs/README-sai-virt.md.
 *
 * max_vms alone let a host run out of memory: seven of our VMs, with their
 * overlays held in RAM on /dev/shm, beside a static 8GB builder VM, on a
 * 62GB host.  The kernel killed the static builder, and we were stopped long
 * enough to give up on every VM we had.
 *
 * A VM doesn't take the RAM it's given when it starts, but as its guest
 * touches it, and the guest's page cache gets round to all of it in the
 * end.  And its overlay grows as it writes.  So what the host has available
 * now isn't what it'll have once the VMs it already runs are in full swing.
 * We only spawn another if what's available now covers what our running VMs
 * will still take, what the new one will take, and something kept back for
 * the host.
 *
 * How big a platform's overlays get, we learn: the most we've seen one of
 * its VMs' use, kept in state_dir as <platform>.disk-peak, so it outlives us
 * being restarted.
 *
 * Only for Linux, where /proc/meminfo says what's available, and for a
 * backend that can say what its VMs take.
 */

#include <libwebsockets.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include "v-private.h"

/* only rewrite <platform>.disk-peak when it has grown by this much */
#define SAIV_DISK_PEAK_SAVE_KIB		(64 * 1024)
/* the default kept back for the host: 1/16 of its RAM, at least this */
#define SAIV_MEM_RESERVE_MIN_KIB	(1024 * 1024)

/*
 * Lines of a /proc file like /proc/meminfo or /proc/<pid>/status, look like
 *
 *   MemAvailable:   32505856 kB
 *
 * Fill vals[n] with the number after keys[n], which all of them are in kB.
 * Returns 0 if all of them were found.
 */

int
saiv_proc_kib(const char *path, const char * const *keys, uint64_t *vals,
	      int count)
{
	char buf[4096], *p, *nl, *q, *end;
	size_t got = 0, kl;
	unsigned int found = 0;
	ssize_t n;
	int fd, i;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 1;

	while (got < sizeof(buf) - 1 &&
	       (n = read(fd, buf + got, sizeof(buf) - 1 - got)) > 0)
		got += (size_t)n;
	close(fd);
	buf[got] = '\0';

	for (p = buf; *p; p = nl + 1) {
		nl = strchr(p, '\n');
		if (nl)
			*nl = '\0';

		for (i = 0; i < count; i++) {
			kl = strlen(keys[i]);
			if (strncmp(p, keys[i], kl) || p[kl] != ':')
				continue;

			q = p + kl + 1;
			while (*q == ' ' || *q == '\t')
				q++;
			vals[i] = strtoull(q, &end, 10);
			if (end != q)
				found |= 1u << i;
		}

		if (!nl)
			break;
	}

	return found != (1u << count) - 1;
}

static int
saiv_disk_peak_path(const saiv_plat_t *vp, char *path, size_t len)
{
	if (strchr(vp->name, '/'))
		return 1;

	lws_snprintf(path, len, "%s/%s.disk-peak", virt.state_dir, vp->name);

	return 0;
}

/*
 * Like the VMs' tokens in v-token.c: state_dir may be /dev/shm, anybody's
 * to write in, so the file is made new each time, ours alone, and never
 * through a link somebody left there
 */

static void
saiv_disk_peak_save(saiv_plat_t *vp)
{
	char path[256], buf[32];
	size_t n;
	int fd;

	if (saiv_disk_peak_path(vp, path, sizeof(path)))
		return;
	unlink(path);

	fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
		  0600);
	if (fd < 0) {
		lwsl_err("%s: unable to create %s: errno %d\n", __func__, path,
			 errno);
		return;
	}

	n = (size_t)lws_snprintf(buf, sizeof(buf), "%llu\n",
				 (unsigned long long)vp->disk_peak_kib);
	if (write(fd, buf, n) != (ssize_t)n)
		lwsl_err("%s: unable to write %s: errno %d\n", __func__, path,
			 errno);
	else
		vp->disk_peak_saved_kib = vp->disk_peak_kib;

	close(fd);
}

/* what the sai-virt before us learned of each platform's overlays */

void
saiv_mem_load(void)
{
	lws_start_foreach_dll(struct lws_dll2 *, d, virt.plat_owner.head) {
		saiv_plat_t *vp = lws_container_of(d, saiv_plat_t, list);
		char path[256], buf[32], *end;
		unsigned long long v;
		struct stat st;
		ssize_t n;
		int fd;

		if (saiv_disk_peak_path(vp, path, sizeof(path)))
			continue;

		fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
		if (fd < 0)
			continue;

		if (fstat(fd, &st) || !S_ISREG(st.st_mode) ||
		    st.st_uid != geteuid() || (st.st_mode & 077)) {
			lwsl_warn("%s: %s isn't ours alone, ignoring it\n",
				  __func__, path);
			close(fd);
			continue;
		}

		n = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (n <= 0)
			continue;
		buf[n] = '\0';

		v = strtoull(buf, &end, 10);
		if (end == buf || (*end && *end != '\n'))
			continue;

		vp->disk_peak_kib	= v;
		vp->disk_peak_saved_kib	= v;

		lwsl_notice("%s: %s VMs' disks have taken up to %llu MiB of "
			    "RAM\n", __func__, vp->name, v / 1024);
	} lws_end_foreach_dll(d);
}

/* what the VM takes now, noting how big its platform's overlays get */

static void
saiv_mem_vm(saiv_vm_t *vm, uint64_t *ram_kib, uint64_t *disk_kib)
{
	saiv_plat_t *vp = vm->plat;

	virt.ops->vm_mem(&virt, vm, ram_kib, disk_kib);

	if (*disk_kib <= vp->disk_peak_kib)
		return;

	vp->disk_peak_kib = *disk_kib;
	if (vp->disk_peak_kib >= vp->disk_peak_saved_kib +
						SAIV_DISK_PEAK_SAVE_KIB)
		saiv_disk_peak_save(vp);
}

/*
 * Keep up with how big the VM's overlay has got, eg, every watch, and just
 * before it's destroyed, when it's at its biggest
 */

void
saiv_mem_sample(saiv_vm_t *vm)
{
	uint64_t ram, disk;

	if (!virt.ops || !virt.ops->vm_mem)
		return;

	saiv_mem_vm(vm, &ram, &disk);
}

/*
 * Has the host the memory for another VM of the platform, as well as all
 * that the VMs it runs already will take?  1 if so, or if we can't tell.
 */

int
saiv_mem_fits(saiv_plat_t *vp)
{
#if defined(__linux__)
	static const char * const keys[] = { "MemTotal", "MemAvailable" };
	uint64_t mi[2], owed = 0, need, reserve, ram, disk;

	if (!virt.ops || !virt.ops->vm_mem || !virt.ops->plat_ram_kib ||
	    saiv_proc_kib("/proc/meminfo", keys, mi, 2))
		return 1;

	lws_start_foreach_dll(struct lws_dll2 *, d, virt.plat_owner.head) {
		saiv_plat_t *p = lws_container_of(d, saiv_plat_t, list);

		if (!p->vm_owner.count && p != vp)
			continue;

		if (!p->ram_kib)
			p->ram_kib = virt.ops->plat_ram_kib(&virt, p);

		lws_start_foreach_dll(struct lws_dll2 *, v, p->vm_owner.head) {
			saiv_vm_t *vm = lws_container_of(v, saiv_vm_t, list);

			saiv_mem_vm(vm, &ram, &disk);

			if (p->ram_kib > ram)
				owed += p->ram_kib - ram;
			if (p->disk_peak_kib > disk)
				owed += p->disk_peak_kib - disk;
		} lws_end_foreach_dll(v);
	} lws_end_foreach_dll(d);

	need = vp->ram_kib + vp->disk_peak_kib;

	if (virt.mem_reserve_mb)
		reserve = (uint64_t)virt.mem_reserve_mb * 1024;
	else {
		reserve = mi[0] / 16;
		if (reserve < SAIV_MEM_RESERVE_MIN_KIB)
			reserve = SAIV_MEM_RESERVE_MIN_KIB;
	}

	if (mi[1] >= owed + need + reserve) {
		if (vp->mem_held)
			lwsl_notice("%s: there's the memory for %s again\n",
				    __func__, vp->name);
		vp->mem_held = 0;

		return 1;
	}

	if (!vp->mem_held)
		lwsl_notice("%s: not spawning for %s until there's the memory: "
			    "it takes %llu MiB (RAM %llu, disk %llu), the host "
			    "has %llu MiB available, our %d VMs will still take "
			    "%llu MiB of that, and %llu MiB is kept back\n",
			    __func__, vp->name,
			    (unsigned long long)(need / 1024),
			    (unsigned long long)(vp->ram_kib / 1024),
			    (unsigned long long)(vp->disk_peak_kib / 1024),
			    (unsigned long long)(mi[1] / 1024),
			    virt.running_vms,
			    (unsigned long long)(owed / 1024),
			    (unsigned long long)(reserve / 1024));
	vp->mem_held = 1;

	return 0;
#else
	return 1;
#endif
}
