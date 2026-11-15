/*
 * sai-virt - v-vz.c
 *
 * Copyright (C) 2019 - 2026 Andy Green <andy@warmcat.com>
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation:
 *  version 2.1 of the License.
 *
 * VMs on macOS, run by Apple's Virtualization.framework.
 *
 * The framework is only for Objective-C and Swift, and a VM only lives as long
 * as the process that started it.  So each VM is run by a helper process of
 * its own, sai-vz (src/virt/vz/sai-vz.m), which we start and leave running:
 * like libvirt's VMs, ours carry on when we are restarted, and the sai-virt
 * after us takes them on again.
 *
 * A basis VM is a bundle directory, made by "sai-vz install", see
 * README-sai-virt.md:
 *
 *   disk.img      the VM's disk
 *   aux.img       its macOS auxiliary storage (its NVRAM)
 *   hw-model      the hardware model it was installed for
 *   machine-id    its machine identifier
 *   config.json   its cpus and memory
 *
 * A VM we spawn from it is a copy of the bundle in our state_dir, under the
 * VM's name, made with clonefile(): on APFS that takes no time and no space,
 * the VM's disk only takes what it writes.  So state_dir has to be on the
 * same APFS volume as the basis bundles.
 *
 * The helper holds an exclusive flock() on "lock" in the VM's directory for
 * as long as it runs: the lock is taken here before the helper is started and
 * handed to it, so there's no moment it's running and not holding it.  The
 * lock being held is how we know the VM runs, whatever became of us in
 * between, and with no guessing about pids being used again.  The helper's
 * pid is in "pid" there, for stopping it, and what it says in "sai-vz.log".
 */

#include <libwebsockets.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/clonefile.h>

#include "v-private.h"

#if !defined(SAI_VZ_HELPER)
#define SAI_VZ_HELPER "/usr/local/bin/sai-vz"
#endif

/* Apple's limit on macOS VMs running at once on one host */
#define SAIV_VZ_MAX_MACOS_VMS		2

/* how long, in 50ms waits, we give the helper to go after each signal */
#define SAIV_VZ_STOP_WAITS		20

static const char * const bundle_files[] = {
	"disk.img",
	"aux.img",
	"hw-model",
	"machine-id",
	"config.json",
};

static void
saiv_vz_dir(const saiv_vm_t *vm, char *dir, size_t len)
{
	lws_snprintf(dir, len, "%s/%s", virt.state_dir, vm->name);
}

/*
 * Is the helper running in dir, ie, is its lock held?  1 = yes, 0 = no, -1 =
 * can't tell
 */

static int
saiv_vz_locked(const char *dir)
{
	char path[320];
	int fd, r;

	lws_snprintf(path, sizeof(path), "%s/lock", dir);

	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return errno == ENOENT ? 0 : -1;

	if (!flock(fd, LOCK_EX | LOCK_NB)) {
		flock(fd, LOCK_UN);
		r = 0;
	} else
		r = errno == EWOULDBLOCK ? 1 : -1;

	close(fd);

	return r;
}

/*
 * The last of what the helper said, when it went without being told to, or
 * didn't manage to start the VM
 */

static void
saiv_vz_log_tail(const char *dir, const char *name)
{
	char path[320], buf[1024];
	const char *p, *e;
	ssize_t n;
	off_t sz;
	int fd;

	lws_snprintf(path, sizeof(path), "%s/sai-vz.log", dir);

	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return;

	sz = lseek(fd, 0, SEEK_END);
	if (sz > (off_t)sizeof(buf) - 1)
		lseek(fd, sz - (off_t)sizeof(buf) + 1, SEEK_SET);
	else
		lseek(fd, 0, SEEK_SET);

	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return;
	buf[n] = '\0';

	/* whole lines only, the first may be cut */
	p = buf;
	if (sz > (off_t)sizeof(buf) - 1) {
		p = strchr(buf, '\n');
		if (!p)
			return;
		p++;
	}

	while (*p) {
		e = strchr(p, '\n');
		if (!e)
			e = p + strlen(p);
		if (e != p)
			lwsl_notice("%s: %s: sai-vz: %.*s\n", __func__, name,
				    (int)(e - p), p);
		p = *e ? e + 1 : e;
	}
}

static int
saiv_vz_unlink_cb(const char *dirpath, void *user, struct lws_dir_entry *lde)
{
	char path[320];

	if (lde->type == LDOT_DIR)
		return 0;

	lws_snprintf(path, sizeof(path), "%s/%s", dirpath, lde->name);
	if (unlink(path))
		lwsl_err("%s: unable to delete %s: errno %d\n", __func__, path,
			 errno);

	return 0;
}

/* remove a VM's directory, which only has files in it */

static int
saiv_vz_remove_dir(const char *dir)
{
	struct stat st;

	if (lstat(dir, &st))
		return errno == ENOENT ? 0 : 1;

	if (!S_ISDIR(st.st_mode)) {
		lwsl_err("%s: %s isn't a directory, leaving it\n", __func__,
			 dir);
		return 1;
	}

	lws_dir(dir, NULL, saiv_vz_unlink_cb);

	if (rmdir(dir)) {
		lwsl_err("%s: unable to remove %s: errno %d\n", __func__, dir,
			 errno);
		return 1;
	}

	return 0;
}

static pid_t
saiv_vz_pid(const char *dir)
{
	char path[320], buf[24];
	ssize_t n;
	long l;
	int fd;

	lws_snprintf(path, sizeof(path), "%s/pid", dir);

	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return 0;

	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return 0;
	buf[n] = '\0';

	l = strtol(buf, NULL, 10);
	if (l <= 1 || l > 0x7fffffffl)
		return 0;

	return (pid_t)l;
}

/* wait for the helper in dir to let go of its lock, 1 if it did */

static int
saiv_vz_wait_unlocked(const char *dir)
{
	int n;

	for (n = 0; n < SAIV_VZ_STOP_WAITS; n++) {
		if (!saiv_vz_locked(dir))
			return 1;
		usleep(50000);
	}

	return 0;
}

/*
 * Copy the basis bundle to the VM's directory, the big files sharing the
 * basis' blocks until the VM writes them
 */

static int
saiv_vz_clone(const saiv_vm_t *vm, const char *dir)
{
	char src[320], dst[320];
	size_t n;

	if (mkdir(dir, 0700)) {
		lwsl_err("%s: unable to create %s: errno %d\n", __func__, dir,
			 errno);
		return 1;
	}

	for (n = 0; n < LWS_ARRAY_SIZE(bundle_files); n++) {
		lws_snprintf(src, sizeof(src), "%s/%s", vm->plat->base_image,
			     bundle_files[n]);
		lws_snprintf(dst, sizeof(dst), "%s/%s", dir, bundle_files[n]);

		if (clonefile(src, dst, CLONE_NOFOLLOW)) {
			lwsl_err("%s: unable to clone %s to %s: errno %d%s\n",
				 __func__, src, dst, errno, errno == EXDEV ?
				 " (state_dir must be on the basis' APFS "
				 "volume)" : "");
			return 1;
		}
	}

	return 0;
}

static int
ops_vz_init(struct sai_virt *virt)
{
	if (!virt->vz_helper)
		virt->vz_helper = SAI_VZ_HELPER;

	if (access(virt->vz_helper, X_OK)) {
		lwsl_err("%s: the VM helper %s isn't there: set \"vz_helper\" "
			 "in the conf\n", __func__, virt->vz_helper);
		return -1;
	}

	if (virt->max_vms > SAIV_VZ_MAX_MACOS_VMS) {
		lwsl_warn("%s: macOS runs at most %d macOS VMs at once, "
			  "max_vms %d is %d\n", __func__, SAIV_VZ_MAX_MACOS_VMS,
			  virt->max_vms, SAIV_VZ_MAX_MACOS_VMS);
		virt->max_vms = SAIV_VZ_MAX_MACOS_VMS;
	}

	/*
	 * Our helpers are our children until we're restarted: we never wait
	 * for them, the lock says if they run.  This way the system reaps
	 * them, rather than them staying zombies.
	 */
	signal(SIGCHLD, SIG_IGN);

	lwsl_notice("%s: vz ops initialized, helper %s, VMs in %s\n", __func__,
		    virt->vz_helper, virt->state_dir);

	return 0;
}

/*
 * The VMs a sai-virt before us left: the ones still running we carry on
 * with, since they may be in the middle of a task, see saiv_vm_adopt().  The
 * others' directories are no use, and their names would clash with what we
 * spawn.
 */

static int
saiv_vz_scan_cb(const char *dirpath, void *user, struct lws_dir_entry *lde)
{
	struct sai_virt *v = (struct sai_virt *)user;
	char dir[320];
	saiv_plat_t *vp;
	int idx;

	if (lde->type != LDOT_DIR)
		return 0;

	vp = saiv_vm_name_is_ours(v, lde->name, &idx);
	if (!vp)
		return 0;

	lws_snprintf(dir, sizeof(dir), "%s/%s", dirpath, lde->name);

	if (saiv_vz_locked(dir) == 1 &&
	    !saiv_vm_adopt(v, vp, lde->name, idx))
		return 0;

	lwsl_warn("%s: removing VM %s left from before\n", __func__,
		  lde->name);
	saiv_vz_remove_dir(dir);

	return 0;
}

static int
ops_vz_init_scan(struct sai_virt *virt)
{
	if (ops_vz_init(virt))
		return -1;

	lws_dir(virt->state_dir, virt, saiv_vz_scan_cb);

	return 0;
}

static int
ops_vz_spawn(struct sai_virt *virt, struct saiv_vm *vm)
{
	char dir[256], path[320], mac[18], fdn[12], pidbuf[24];
	int lockfd, logfd, n;
	uint8_t m[6];
	pid_t pid;

	lwsl_notice("%s: Spawning ephemeral VM %s for platform %s (basis %s)\n",
		    __func__, vm->name, vm->plat->name, vm->plat->base_image);

	/*
	 * Its disk is cloned from the basis' as it is now: if the basis VM
	 * is running, eg, while it's being updated, that's not a disk anybody
	 * should boot
	 */
	n = saiv_vz_locked(vm->plat->base_image);
	if (n) {
		lwsl_err("%s: basis VM %s %s, refusing to spawn VMs from its "
			 "disk\n", __func__, vm->plat->base_image, n > 0 ?
			 "is running" : "can't be checked");
		return 1;
	}

	saiv_vz_dir(vm, dir, sizeof(dir));

	/*
	 * We pick a name nothing of ours is using... if there's a directory
	 * by that name, it's a leftover nobody will ever clean up
	 */
	n = saiv_vz_locked(dir);
	if (n) {
		lwsl_err("%s: %s %s\n", __func__, dir, n > 0 ?
			 "is running a VM we don't know of" :
			 "can't be checked");
		return 1;
	}
	if (saiv_vz_remove_dir(dir))
		return 1;

	if (saiv_vz_clone(vm, dir))
		goto bail;

	if (saiv_vm_mac(virt, vm, 0, m))
		goto bail;
	lws_snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x",
		     m[0], m[1], m[2], m[3], m[4], m[5]);

	/* the helper's lock, held from before it starts */

	lws_snprintf(path, sizeof(path), "%s/lock", dir);
	lockfd = open(path, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
	if (lockfd < 0) {
		lwsl_err("%s: unable to create %s: errno %d\n", __func__, path,
			 errno);
		goto bail;
	}
	if (flock(lockfd, LOCK_EX | LOCK_NB)) {
		lwsl_err("%s: unable to lock %s: errno %d\n", __func__, path,
			 errno);
		close(lockfd);
		goto bail;
	}

	lws_snprintf(path, sizeof(path), "%s/sai-vz.log", dir);
	logfd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
			   O_APPEND | O_CLOEXEC, 0600);
	if (logfd < 0) {
		lwsl_err("%s: unable to create %s: errno %d\n", __func__, path,
			 errno);
		close(lockfd);
		goto bail;
	}

	lws_snprintf(fdn, sizeof(fdn), "%d", lockfd);

	pid = fork();
	if (pid < 0) {
		lwsl_err("%s: fork failed: errno %d\n", __func__, errno);
		close(logfd);
		close(lockfd);
		goto bail;
	}

	if (!pid) {
		const char *argv[] = { "sai-vz", "boot", dir, "--mac", mac,
				       "--lock-fd", fdn, NULL };
		struct rlimit rl;
		int fd, top = 4096;

		/*
		 * Its own session, so whatever stops us, eg, launchd
		 * stopping our process group, doesn't stop the VMs
		 */
		setsid();

		fd = open("/dev/null", O_RDONLY);
		if (fd >= 0 && fd != 0) {
			dup2(fd, 0);
			close(fd);
		}
		dup2(logfd, 1);
		dup2(logfd, 2);

		/*
		 * Nothing else of ours goes with it, in particular not our
		 * listening socket, which would stay bound while the VM runs
		 * and keep the sai-virt after us from listening
		 */
		if (!getrlimit(RLIMIT_NOFILE, &rl) && rl.rlim_cur < 65536)
			top = (int)rl.rlim_cur;
		for (fd = 3; fd < top; fd++)
			if (fd != lockfd)
				close(fd);

		execv(virt->vz_helper, (char * const *)argv);
		_exit(127);
	}

	close(logfd);
	close(lockfd);

	lws_snprintf(path, sizeof(path), "%s/pid", dir);
	n = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,
		 0600);
	if (n >= 0) {
		int l = lws_snprintf(pidbuf, sizeof(pidbuf), "%d\n", (int)pid);

		if (write(n, pidbuf, (size_t)l) != (ssize_t)l)
			lwsl_err("%s: unable to write %s\n", __func__, path);
		close(n);
	} else
		lwsl_err("%s: unable to create %s: errno %d\n", __func__, path,
			 errno);

	lwsl_notice("%s: %s started, sai-vz pid %d, mac %s\n", __func__,
		    vm->name, (int)pid, mac);

	return 0;

bail:
	saiv_vz_remove_dir(dir);

	return 1;
}

/*
 * Returns 0 only if the helper is confirmed gone, with the VM, and the VM's
 * directory removed.  Otherwise the caller keeps the VM's name reserved and
 * tries again later.
 */

static int
ops_vz_destroy(struct sai_virt *virt, struct saiv_vm *vm)
{
	char dir[256];
	pid_t pid;
	int r;

	lwsl_notice("%s: Destroying ephemeral VM: %s\n", __func__, vm->name);

	saiv_vz_dir(vm, dir, sizeof(dir));

	r = saiv_vz_locked(dir);
	if (r < 0) {
		lwsl_err("%s: unable to tell if %s runs\n", __func__, vm->name);
		return 1;
	}

	if (r) {
		/*
		 * While the lock is held the helper is alive, so the pid it
		 * was started with is still its
		 */
		pid = saiv_vz_pid(dir);
		if (!pid) {
			lwsl_err("%s: %s runs, but its pid is unknown\n",
				 __func__, vm->name);
			return 1;
		}

		/* the helper stops the VM and exits... */
		kill(pid, SIGTERM);
		if (!saiv_vz_wait_unlocked(dir)) {
			/*
			 * ... or it's stuck: when it's gone, its VM's process
			 * goes with it
			 */
			lwsl_warn("%s: %s didn't stop, killing its sai-vz\n",
				  __func__, vm->name);
			kill(pid, SIGKILL);
			if (!saiv_vz_wait_unlocked(dir)) {
				lwsl_err("%s: %s's sai-vz %d won't go\n",
					 __func__, vm->name, (int)pid);
				return 1;
			}
		}
	} else
		lwsl_notice("%s: %s already stopped\n", __func__, vm->name);

	saiv_vz_remove_dir(dir);

	return 0;
}

static int
ops_vz_alive(struct sai_virt *virt, struct saiv_vm *vm)
{
	char dir[256];
	int r;

	saiv_vz_dir(vm, dir, sizeof(dir));

	r = saiv_vz_locked(dir);
	if (!r) {
		/* we didn't stop it: what it said may say why it stopped */
		lwsl_err("%s: %s's sai-vz has gone\n", __func__, vm->name);
		saiv_vz_log_tail(dir, vm->name);
	}

	return r;
}

/*
 * One "hw_address=1,2:3e:4:5a:6:7" from the leases: the hardware type, then
 * the MAC, its bytes without leading zeros
 */

static int
saiv_vz_lease_mac(const char *p, size_t len, uint8_t mac[6])
{
	const char *end = p + len;
	int n = 0, digits = 0, v = 0;

	if (len < 2 || p[0] != '1' || p[1] != ',')
		return 1;
	p += 2;

	for (; p <= end; p++) {
		if (p == end || *p == ':') {
			if (!digits || n == 6)
				return 1;
			mac[n++] = (uint8_t)v;
			v = digits = 0;
			continue;
		}

		if (++digits > 2)
			return 1;
		if (*p >= '0' && *p <= '9')
			v = (v << 4) | (*p - '0');
		else if (*p >= 'a' && *p <= 'f')
			v = (v << 4) | (*p - 'a' + 10);
		else if (*p >= 'A' && *p <= 'F')
			v = (v << 4) | (*p - 'A' + 10);
		else
			return 1;
	}

	return n != 6;
}

/*
 * Does this VM have the address ip?  The VMs are on the framework's NAT,
 * whose addresses macOS's DHCP server, bootpd, gives out, and lists in
 * /var/db/dhcpd_leases, as blocks like
 *
 *   {
 *           name=...
 *           ip_address=192.168.64.3
 *           hw_address=1,2:3e:4:5a:6:7
 *           identifier=1,2:3e:4:5a:6:7
 *           lease=0x67b5c2a1
 *   }
 *
 * So it's ours if there's a block with ip, and the MAC we gave the VM.
 */

static int
ops_vz_has_addr(struct sai_virt *virt, struct saiv_vm *vm, const char *ip)
{
	char buf[1024], line[256], lip[48];
	uint8_t want[6], lmac[6];
	size_t ll = 0, iplen = strlen(ip);
	int fd, n, i, have_mac = 0, found = 0;
	const char *p;

	if (saiv_vm_mac(virt, vm, 0, want))
		return -1;

	fd = open("/var/db/dhcpd_leases", O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		lwsl_err("%s: unable to read the DHCP leases: errno %d\n",
			 __func__, errno);
		return -1;
	}

	lip[0] = '\0';

	while (!found && (n = (int)read(fd, buf, sizeof(buf))) > 0) {
		for (i = 0; i < n && !found; i++) {
			if (buf[i] != '\n') {
				if (ll < sizeof(line) - 1)
					line[ll++] = buf[i];
				continue;
			}

			line[ll] = '\0';
			p = line;
			while (*p == ' ' || *p == '\t')
				p++;
			ll = 0;

			if (*p == '{') {
				lip[0] = '\0';
				have_mac = 0;
				continue;
			}

			if (!strncmp(p, "ip_address=", 11)) {
				lws_strncpy(lip, p + 11, sizeof(lip));
				continue;
			}

			if (!strncmp(p, "hw_address=", 11)) {
				have_mac = !saiv_vz_lease_mac(p + 11,
						strlen(p + 11), lmac) &&
					   !memcmp(lmac, want, sizeof(want));
				continue;
			}

			if (*p == '}' && have_mac && strlen(lip) == iplen &&
			    !strcmp(lip, ip))
				found = 1;
		}
	}

	close(fd);

	if (!found)
		lwsl_notice("%s: %s isn't %s, the DHCP leases don't give it "
			    "to %02x:%02x:%02x:%02x:%02x:%02x\n", __func__, ip,
			    vm->name, want[0], want[1], want[2], want[3],
			    want[4], want[5]);

	return found;
}

const sai_virt_ops_t ops_vz = {
	.name = "vz",
	.init = ops_vz_init_scan,
	.spawn = ops_vz_spawn,
	.destroy = ops_vz_destroy,
	.alive = ops_vz_alive,
	.has_addr = ops_vz_has_addr,
};
