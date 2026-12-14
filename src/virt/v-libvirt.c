/*
 * sai-virt - v-libvirt.c
 *
 * Copyright (C) 2019 - 2026 Andy Green <andy@warmcat.com>
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation:
 *  version 2.1 of the License.
 */

#include <libwebsockets.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <libvirt/libvirt.h>
#include <libvirt/virterror.h>

#include "v-private.h"

static virConnectPtr conn;

static char *
replace_string(const char *orig, const char *rep, const char *with)
{
	char *result;
	char *ins;
	char *tmp;
	size_t len_rep;
	size_t len_with;
	size_t len_front;
	size_t count;

	if (!orig || !rep)
		return NULL;
	len_rep = strlen(rep);
	if (len_rep == 0)
		return NULL;
	if (!with)
		with = "";
	len_with = strlen(with);

	ins = (char *)orig;
	for (count = 0; (tmp = strstr(ins, rep)); ++count) {
		ins = tmp + len_rep;
	}

	tmp = result = malloc(strlen(orig) + (count * len_with) + 1);
	if (!result)
		return NULL;

	while (count--) {
		ins = strstr(orig, rep);
		len_front = lws_ptr_diff_size_t(ins, orig);
		tmp = strncpy(tmp, orig, len_front) + len_front;
		tmp = strcpy(tmp, with) + len_with;
		orig += len_front + len_rep;
	}
	strcpy(tmp, orig);
	return result;
}

static void
strip_xml_tags(char *xml, const char *start_tag, const char *end_tag)
{
	char *start;
	while ((start = strstr(xml, start_tag))) {
		char *end = strstr(start, end_tag);
		if (!end)
			break;
		end += strlen(end_tag);
		memmove(start, end, strlen(end) + 1);
	}
}

/*
 * libvirtd / virtqemud can restart, or our connection can otherwise go stale,
 * under us.  A dead connection stays dead, so check it and reopen on demand
 * before every operation.
 */

static virConnectPtr
saiv_libvirt_conn(void)
{
	if (conn) {
		if (virConnectIsAlive(conn) == 1)
			return conn;

		lwsl_warn("%s: libvirt connection is dead, reopening\n",
			  __func__);
		virConnectClose(conn);
		conn = NULL;
	}

	conn = virConnectOpen("qemu:///system");
	if (!conn)
		lwsl_err("%s: Failed to open connection to qemu:///system\n",
			 __func__);

	return conn;
}

/*
 * After a failed lookup / action, distinguish "the domain doesn't exist" from
 * "we couldn't find out" (eg, connection trouble)
 */

static int
saiv_libvirt_no_domain(void)
{
	virErrorPtr e = virGetLastError();

	return e && e->code == VIR_ERR_NO_DOMAIN;
}

#if defined(__linux__)
/*
 * The pid of a running domain's qemu, from where libvirt's qemu driver keeps
 * it, or -1.  The process must still be a qemu, so a pid file left from a
 * domain that's gone, its pid since reused, isn't taken for it.
 */

static int
saiv_libvirt_qemu_pid(const char *name)
{
	char path[128], buf[24];
	long pid;
	ssize_t n;
	char *e;
	int fd;

	lws_snprintf(path, sizeof(path), "/run/libvirt/qemu/%s.pid", name);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';

	pid = strtol(buf, &e, 10);
	if (e == buf || (*e && *e != '\n') || pid <= 1 || pid > 0x3fffffff)
		return -1;

	lws_snprintf(path, sizeof(path), "/proc/%ld/comm", pid);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n < 4 || strncmp(buf, "qemu", 4))
		return -1;

	return (int)pid;
}

/*
 * When the host runs out of memory, the kernel kills the process with the
 * highest oom_score: roughly the thousandths of the RAM it uses, plus its
 * oom_score_adj.  Without this, that's the biggest, which on a virt host is
 * a VM: an 8GB static builder VM sharing the host was the one killed, and
 * stayed down until somebody noticed.  Our VMs are the ones whose loss costs
 * least: sai-server retries what was in one, and we spawn another.  So their
 * qemus are made the first choice, ahead of the host's own processes and
 * other VMs, whatever their size.
 */

#define SAIV_VM_OOM_SCORE_ADJ		"500"

static void
saiv_libvirt_oom_first(const char *name)
{
	char path[64];
	int pid, fd;

	pid = saiv_libvirt_qemu_pid(name);
	if (pid < 0) {
		lwsl_warn("%s: no qemu pid for %s, can't make it first for "
			  "the OOM killer\n", __func__, name);
		return;
	}

	lws_snprintf(path, sizeof(path), "/proc/%d/oom_score_adj", pid);
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0 || write(fd, SAIV_VM_OOM_SCORE_ADJ,
			    strlen(SAIV_VM_OOM_SCORE_ADJ)) < 0)
		lwsl_warn("%s: unable to set %s: errno %d\n", __func__, path,
			  errno);
	if (fd >= 0)
		close(fd);
}
#endif

static void
saiv_libvirt_delete_overlay(virConnectPtr c, const char *vm_name)
{
	virStoragePoolPtr pool;
	virStorageVolPtr vol;
	char vol_name[128];

	pool = virStoragePoolLookupByName(c, "sai_shm");
	if (!pool)
		return;

	lws_snprintf(vol_name, sizeof(vol_name), "%s.qcow2", vm_name);
	vol = virStorageVolLookupByName(pool, vol_name);
	if (vol) {
		if (virStorageVolDelete(vol, 0) < 0)
			lwsl_err("%s: failed to delete overlay %s\n",
				 __func__, vol_name);
		virStorageVolFree(vol);
	}
	virStoragePoolFree(pool);
}

/*
 * Show what disk images a domain's XML refers to, for whoever has to fix a
 * base_image that matches none of them
 */

static void
saiv_libvirt_log_disk_sources(const char *xml)
{
	const char *p = xml, *e;

	while ((p = strstr(p, "<source file='"))) {
		p += 14;
		e = strchr(p, '\'');
		if (!e)
			break;

		lwsl_err("%s:   basis domain has: %.*s\n", __func__,
			 (int)(e - p), p);
		p = e;
	}
}

/*
 * Say inside the VM what it is, for software running in it: an SMBIOS type 11
 * OEM string, "sai-virt:basis=<basis domain>;vm=<this VM>", that the guest
 * reads from /sys/firmware/dmi/entries/11-0/raw or dmidecode -t 11.  So eg,
 * an inventory agent inside it knows it reports from a transient copy of the
 * basis image, not the basis itself, and which one.
 *
 * The domain's own <sysinfo> and <os><smbios> are kept and added to.  If the
 * basis domain already has the guest see the host's or the emulator's SMBIOS,
 * changing that would change what it sees, so the VM goes unmarked.  Returns
 * the new xml to use instead, or NULL if unmarked; xml is not freed.
 */

static char *
saiv_libvirt_mark(const char *xml, const char *basis, const char *vm_name)
{
	char entry[256], os_tag[128], with[384];
	const char *os, *e;
	char *x1, *x2;

	if (strpbrk(basis, "<>&'\";") || strpbrk(vm_name, "<>&'\";"))
		return NULL;

	if (strstr(xml, "<smbios mode=") &&
	    !strstr(xml, "<smbios mode='sysinfo'/>")) {
		lwsl_notice("%s: %s: basis has its own SMBIOS mode, unmarked\n",
			    __func__, vm_name);
		return NULL;
	}

	lws_snprintf(entry, sizeof(entry),
		     "<entry>sai-virt:basis=%s;vm=%s</entry>", basis, vm_name);

	/* the OEM string, into what sysinfo the basis has, or a new one */
	if (strstr(xml, "<oemStrings>")) {
		lws_snprintf(with, sizeof(with), "<oemStrings>%s", entry);
		x1 = replace_string(xml, "<oemStrings>", with);
	} else if (strstr(xml, "<sysinfo type='smbios'>")) {
		lws_snprintf(with, sizeof(with),
			     "<sysinfo type='smbios'><oemStrings>%s</oemStrings>",
			     entry);
		x1 = replace_string(xml, "<sysinfo type='smbios'>", with);
	} else {
		lws_snprintf(with, sizeof(with),
			     "<sysinfo type='smbios'><oemStrings>%s</oemStrings>"
			     "</sysinfo></domain>", entry);
		x1 = replace_string(xml, "</domain>", with);
	}
	if (!x1)
		return NULL;

	if (strstr(x1, "<smbios mode='sysinfo'/>"))
		return x1;

	/* and the guest to be shown it: <smbios mode='sysinfo'/> in <os> */
	os = strstr(x1, "<os>");
	if (!os)
		os = strstr(x1, "<os ");
	e = os ? strchr(os, '>') : NULL;
	if (!e || e[-1] == '/' || lws_ptr_diff_size_t(e, os) + 1 >= sizeof(os_tag)) {
		free(x1);
		return NULL;
	}
	lws_strnncpy(os_tag, os, lws_ptr_diff_size_t(e, os) + 1, sizeof(os_tag));
	lws_snprintf(with, sizeof(with), "%s<smbios mode='sysinfo'/>", os_tag);
	x2 = replace_string(x1, os_tag, with);
	free(x1);

	return x2;
}

/*
 * Give the VM's NICs their MACs, see saiv_vm_mac(): the basis domain's in xml
 * are overwritten in place.  Returns nonzero if they couldn't be made, then
 * the caller should remove them instead.
 */

static int
saiv_libvirt_set_macs(struct sai_virt *virt, saiv_vm_t *vm, char *xml)
{
	char *p = xml;
	uint8_t h[6];
	int nic = 0, n;

	while ((p = strstr(p, "<mac address='"))) {
		p += 14;
		if (strlen(p) < 18 || p[17] != '\'')
			return 1;

		if (saiv_vm_mac(virt, vm, nic++, h))
			return 1;

		/* exactly the 17 chars of the old one, without a NUL */
		for (n = 0; n < 6; n++) {
			p[n * 3] = "0123456789abcdef"[h[n] >> 4];
			p[n * 3 + 1] = "0123456789abcdef"[h[n] & 15];
		}
		p += 17;
	}

	return 0;
}

static int
ops_libvirt_init(struct sai_virt *virt)
{
	virDomainPtr *doms = NULL;
	virConnectPtr c;
	int n, i;

	c = saiv_libvirt_conn();
	if (!c)
		return 1;

	/*
	 * VMs left by a previous sai-virt instance: running ones we carry on
	 * with, since they may be in the middle of a task.  Any other of ours,
	 * eg, shut off or crashed, is no use, and its name would clash with
	 * what we spawn.
	 */

	n = virConnectListAllDomains(c, &doms,
				     VIR_CONNECT_LIST_DOMAINS_TRANSIENT);
	for (i = 0; i < n; i++) {
		const char *name = virDomainGetName(doms[i]);
		saiv_plat_t *vp;
		int idx, state, reason;

		vp = name ? saiv_vm_name_is_ours(virt, name, &idx) : NULL;
		if (!vp) {
			virDomainFree(doms[i]);
			continue;
		}

		if (virDomainGetState(doms[i], &state, &reason, 0) == 0 &&
		    state == VIR_DOMAIN_RUNNING &&
		    !saiv_vm_adopt(virt, vp, name, idx)) {
#if defined(__linux__)
			/* a sai-virt from before this may have spawned it */
			saiv_libvirt_oom_first(name);
#endif
			virDomainFree(doms[i]);
			continue;
		}

		lwsl_warn("%s: destroying orphaned VM %s\n", __func__, name);
		if (virDomainDestroy(doms[i]) < 0)
			lwsl_err("%s: failed to destroy %s\n", __func__, name);
		saiv_libvirt_delete_overlay(c, name);
		virDomainFree(doms[i]);
	}
	free(doms);

	lwsl_notice("%s: libvirt ops initialized\n", __func__);

	return 0;
}

static int
ops_libvirt_spawn(struct sai_virt *virt, struct saiv_vm *vm)
{
	virDomainPtr dom;
	virStoragePoolPtr pool;
	virStorageVolPtr vol;
	virConnectPtr c;
	char *xml, *xml2, *xml3;
	char vol_xml[1024];
	char overlay_path[256];
	char orig_name_tag[128];
	char new_name_tag[128];
	char orig_source_tag[320];
	char new_source_tag[320];
	const char *shm_pool_xml = "<pool type='dir'><name>sai_shm</name><target><path>/dev/shm</path></target></pool>";

	lwsl_notice("%s: Spawning ephemeral VM %s for platform: %s (base %s)\n", 
			__func__, vm->name, vm->plat->name, vm->plat->base_image);

	c = saiv_libvirt_conn();
	if (!c)
		return 1;

	/*
	 * We pick a name nothing of ours is using... if the hypervisor still
	 * has a domain by that name, it's a leftover nobody will ever clean
	 * up, and it would make the create fail
	 */
	dom = virDomainLookupByName(c, vm->name);
	if (dom) {
		lwsl_warn("%s: stale domain %s exists, destroying it\n",
			  __func__, vm->name);
		if (virDomainDestroy(dom) < 0 && !saiv_libvirt_no_domain() &&
		    virDomainIsActive(dom) != 0) {
			lwsl_err("%s: unable to destroy stale domain %s\n",
				 __func__, vm->name);
			virDomainFree(dom);
			return 1;
		}
		virDomainFree(dom);
	}

	/* 1. Ensure the /dev/shm storage pool exists */
	pool = virStoragePoolLookupByName(c, "sai_shm");
	if (!pool) {
		pool = virStoragePoolCreateXML(c, shm_pool_xml, 0);
		if (!pool) {
			lwsl_err("Failed to create transient shm storage pool\n");
			return 1;
		}
	} else {
		/* If it exists but is inactive, start it */
		int active = virStoragePoolIsActive(pool);
		if (active == 0)
			virStoragePoolCreate(pool, 0);
	}

	long capacity_size = 20;
	const char *capacity_unit = "G";
	if (vm->plat->overlay_size[0]) {
		char *p;
		capacity_size = strtol(vm->plat->overlay_size, &p, 10);
		if (p && *p)
			capacity_unit = p;
	}

	/* 2. Create the overlay volume using libvirt API */
	lws_snprintf(vol_xml, sizeof(vol_xml),
		"<volume>"
		"  <name>%s.qcow2</name>"
		"  <capacity unit='%s'>%ld</capacity>"
		"  <target><format type='qcow2'/></target>"
		"  <backingStore>"
		"    <path>%s</path>"
		"    <format type='qcow2'/>"
		"  </backingStore>"
		"</volume>",
		vm->name, 
		capacity_unit, capacity_size,
		vm->plat->base_image);

	/* Ensure no stale volume exists */
	char vol_name[128];
	lws_snprintf(vol_name, sizeof(vol_name), "%s.qcow2", vm->name);
	vol = virStorageVolLookupByName(pool, vol_name);
	if (vol) {
		lwsl_notice("Stale storage volume %s found, deleting...\n", vol_name);
		virStorageVolDelete(vol, 0);
		virStorageVolFree(vol);
	}

	vol = virStorageVolCreateXML(pool, vol_xml, 0);
	if (!vol) {
		lwsl_err("Failed to create libvirt storage volume for overlay\n");
		virStoragePoolFree(pool);
		return 1;
	}
	virStorageVolFree(vol);
	virStoragePoolFree(pool);

	lws_snprintf(overlay_path, sizeof(overlay_path), "/dev/shm/%s.qcow2", vm->name);

	/* 3. Get base domain XML and manipulate it */
	dom = virDomainLookupByName(c, vm->plat->name);
	if (!dom) {
		lwsl_err("Failed to find base domain %s\n", vm->plat->name);
		goto bail;
	}

	/*
	 * Its disk is the backing file of every VM we spawn from it: if
	 * something is writing it, the overlays on it get corrupted
	 */
	if (virDomainIsActive(dom) == 1) {
		lwsl_err("%s: basis domain %s is running, refusing to spawn "
			 "VMs backed by its disk\n", __func__, vm->plat->name);
		virDomainFree(dom);
		goto bail;
	}

	/* what each VM of it is given, if that was changed, see v-mem.c */
	{
		unsigned long kib = virDomainGetMaxMemory(dom);

		if (kib)
			vm->plat->ram_kib = kib;
	}

	xml = virDomainGetXMLDesc(dom, 0);
	virDomainFree(dom);

	if (!xml) {
		lwsl_err("Failed to get XML for base domain\n");
		goto bail;
	}

	/* Replace <name>base</name> with <name>vm->name</name> */
	lws_snprintf(orig_name_tag, sizeof(orig_name_tag), "<name>%s</name>", vm->plat->name);
	lws_snprintf(new_name_tag, sizeof(new_name_tag), "<name>%s</name>", vm->name);
	xml2 = replace_string(xml, orig_name_tag, new_name_tag);
	free(xml);

	/* Replace <source file='base_image'/> with <source file='overlay_path'/> */
	lws_snprintf(orig_source_tag, sizeof(orig_source_tag), "file='%s'", vm->plat->base_image);
	lws_snprintf(new_source_tag, sizeof(new_source_tag), "file='%s'", overlay_path);
	xml3 = replace_string(xml2, orig_source_tag, new_source_tag);
	free(xml2);

	if (!xml3) {
		lwsl_err("Failed to manipulate XML\n");
		goto bail;
	}

	/*
	 * If base_image in our conf doesn't match the basis domain's disk
	 * exactly, nothing was replaced, and the VM would boot writing the
	 * basis image itself, as would every other one we spawn
	 */
	if (!strstr(xml3, new_source_tag)) {
		lwsl_err("%s: base_image %s is not a disk of basis domain %s, "
			 "refusing to spawn\n", __func__, vm->plat->base_image,
			 vm->plat->name);
		saiv_libvirt_log_disk_sources(xml3);
		free(xml3);
		goto bail;
	}

	/* Remove UUID so libvirt generates a new one, avoiding conflicts with the base VM */
	strip_xml_tags(xml3, "<uuid>", "</uuid>");
	/*
	 * Each VM slot gets MACs of its own, the same every time it's
	 * spawned.  The builder inside finds out which VM it is by asking
	 * us, and we recognize it by the address that gets it, see
	 * ops_libvirt_has_addr()
	 */
	if (saiv_libvirt_set_macs(virt, vm, xml3))
		/* libvirt makes up random ones */
		strip_xml_tags(xml3, "<mac address=", "/>");

	{
		char *marked = saiv_libvirt_mark(xml3, vm->plat->name, vm->name);

		if (marked) {
			free(xml3);
			xml3 = marked;
		}
	}

	/* 4. Boot the transient domain */
	dom = virDomainCreateXML(c, xml3, 0);
	free(xml3);

	if (!dom) {
		lwsl_err("Failed to create transient domain %s\n", vm->name);
		goto bail;
	}

	virDomainFree(dom);
	lwsl_notice("Successfully spawned ephemeral VM %s\n", vm->name);
#if defined(__linux__)
	saiv_libvirt_oom_first(vm->name);
#endif

	return 0;

bail:
	saiv_libvirt_delete_overlay(c, vm->name);

	return 1;
}

/*
 * Returns 0 only if the domain is confirmed gone (and its overlay deleted).
 * Otherwise the caller must keep the VM's name reserved and retry later.
 */

static int
ops_libvirt_destroy(struct sai_virt *virt, struct saiv_vm *vm)
{
	virDomainPtr dom;
	virConnectPtr c;

	lwsl_notice("%s: Destroying ephemeral VM: %s\n", __func__, vm->name);

	c = saiv_libvirt_conn();
	if (!c)
		return 1;

	dom = virDomainLookupByName(c, vm->name);
	if (dom) {
		if (virDomainDestroy(dom) < 0 && !saiv_libvirt_no_domain() &&
		    virDomainIsActive(dom) != 0) {
			lwsl_err("%s: failed to destroy %s\n", __func__,
				 vm->name);
			virDomainFree(dom);
			return 1;
		}
		virDomainFree(dom);
	} else {
		if (!saiv_libvirt_no_domain()) {
			lwsl_err("%s: unable to look up %s\n", __func__,
				 vm->name);
			return 1;
		}
		lwsl_notice("%s: domain %s already gone\n", __func__,
			    vm->name);
	}

	saiv_libvirt_delete_overlay(c, vm->name);

	return 0;
}

static int
ops_libvirt_alive(struct sai_virt *virt, struct saiv_vm *vm)
{
	int state, reason, r = 1;
	virDomainPtr dom;
	virConnectPtr c;

	c = saiv_libvirt_conn();
	if (!c)
		return -1;

	dom = virDomainLookupByName(c, vm->name);
	if (!dom)
		return saiv_libvirt_no_domain() ? 0 : -1;

	if (virDomainGetState(dom, &state, &reason, 0) < 0) {
		r = saiv_libvirt_no_domain() ? 0 : -1;
		goto out;
	}

	switch (state) {
	case VIR_DOMAIN_SHUTOFF:
	case VIR_DOMAIN_CRASHED:
		r = 0;
		break;
	case VIR_DOMAIN_PAUSED:
		/* it won't progress again, it's no use to anybody */
		if (reason == VIR_DOMAIN_PAUSED_IOERROR) {
			lwsl_err("%s: %s paused on I/O error (is the overlay "
				 "storage in /dev/shm full?)\n", __func__,
				 vm->name);
			r = 0;
		}
		if (reason == VIR_DOMAIN_PAUSED_CRASHED) {
			lwsl_err("%s: %s guest crashed\n", __func__, vm->name);
			r = 0;
		}
		break;
	}

out:
	virDomainFree(dom);

	return r;
}

#if defined(__linux__)
/*
 * The idx'th whitespace-separated field of line, or NULL
 */

static const char *
saiv_field(const char *line, int idx, size_t *len)
{
	const char *p = line, *s;

	while (1) {
		while (*p == ' ' || *p == '\t')
			p++;
		if (!*p)
			return NULL;

		s = p;
		while (*p && *p != ' ' && *p != '\t')
			p++;

		if (!idx--) {
			*len = lws_ptr_diff_size_t(p, s);
			return s;
		}
	}
}

/*
 * What MAC does the host's neighbour table have for IPv4 address ip?  Lines
 * of /proc/net/arp look like
 *
 *   10.199.0.149   0x1   0x2   52:54:00:12:34:56   *   br0
 *
 * where flags 0x0 is an entry that never resolved.  Returns 0 and fills mac
 * if there is one.
 */

static int
saiv_host_neigh_mac(const char *ip, char *mac, size_t mac_len)
{
	char buf[1024], line[256];
	size_t ll = 0, flen, iplen = strlen(ip);
	const char *f;
	int fd, n, i, r = 1;

	fd = open("/proc/net/arp", O_RDONLY);
	if (fd < 0)
		return -1;

	while (r && (n = (int)read(fd, buf, sizeof(buf))) > 0) {
		for (i = 0; i < n && r; i++) {
			if (buf[i] != '\n') {
				if (ll < sizeof(line) - 1)
					line[ll++] = buf[i];
				continue;
			}

			line[ll] = '\0';
			ll = 0;

			f = saiv_field(line, 0, &flen);
			if (!f || flen != iplen || strncmp(f, ip, flen))
				continue;

			f = saiv_field(line, 2, &flen);
			if (!f || (flen == 3 && !strncmp(f, "0x0", 3)))
				continue; /* incomplete */

			f = saiv_field(line, 3, &flen);
			if (!f || flen != 17)
				continue;

			lws_strnncpy(mac, f, flen, mac_len);
			r = 0;
		}
	}

	close(fd);

	return r;
}

/*
 * Does the running domain have a NIC with this MAC?
 */

static int
saiv_dom_has_mac(virDomainPtr dom, const char *mac)
{
	char *xml = virDomainGetXMLDesc(dom, 0);
	const char *p;
	int r = 0;

	if (!xml)
		return -1;

	for (p = xml; !r && (p = strstr(p, "<mac address='")); p += 14)
		if (!strncasecmp(p + 14, mac, 17) && p[14 + 17] == '\'')
			r = 1;

	free(xml);

	return r;
}
#endif

/*
 * Does this VM have the address ip?  We ask what libvirt's DHCP server leased
 * it, and failing that, what libvirt finds in the host's ARP table for its
 * NICs' MACs.
 *
 * libvirt's ARP lookup only covers NICs on a libvirt network though, not
 * <interface type='bridge'> straight onto a bridge like the host's LAN, where
 * libvirt has no DHCP lease either.  So failing both, we look up the MAC the
 * host has for ip ourselves, and see if it's one of the VM's.  The VM has just
 * talked to us from that address, so the host will have it.
 *
 * If none of that finds it, say what we were told about the VM, otherwise
 * there's no way to see why a builder's /whoami was refused.
 */

static int
ops_libvirt_has_addr(struct sai_virt *virt, struct saiv_vm *vm, const char *ip)
{
	static const unsigned int srcs[] = {
		VIR_DOMAIN_INTERFACE_ADDRESSES_SRC_LEASE,
		VIR_DOMAIN_INTERFACE_ADDRESSES_SRC_ARP,
	};
	static const char * const src_names[] = { "lease", "arp" };
	char seen[384], *p = seen, *end = seen + sizeof(seen);
	virDomainInterfacePtr *ifs;
	int s, n, i, found = 0;
	virDomainPtr dom;
	virConnectPtr c;
	unsigned int j;

	*p = '\0';

	c = saiv_libvirt_conn();
	if (!c)
		return -1;

	dom = virDomainLookupByName(c, vm->name);
	if (!dom)
		return saiv_libvirt_no_domain() ? 0 : -1;

	for (s = 0; s < (int)LWS_ARRAY_SIZE(srcs) && !found; s++) {
		ifs = NULL;
		n = virDomainInterfaceAddresses(dom, &ifs, srcs[s], 0);

		p += lws_snprintf(p, lws_ptr_diff_size_t(end, p), "%s%s:",
				  s ? ", " : "", src_names[s]);
		if (n < 0)
			p += lws_snprintf(p, lws_ptr_diff_size_t(end, p),
					  " failed (%s)",
					  virGetLastErrorMessage());
		else if (!n)
			p += lws_snprintf(p, lws_ptr_diff_size_t(end, p),
					  " none");

		for (i = 0; i < n; i++) {
			for (j = 0; j < ifs[i]->naddrs; j++) {
				if (!ifs[i]->addrs[j].addr)
					continue;

				p += lws_snprintf(p, lws_ptr_diff_size_t(end, p),
						  " %s (%s)", ifs[i]->addrs[j].addr,
						  ifs[i]->hwaddr ? ifs[i]->hwaddr :
								   "?");
				if (!strcmp(ifs[i]->addrs[j].addr, ip))
					found = 1;
			}

			virDomainInterfaceFree(ifs[i]);
		}
		free(ifs);
	}

#if defined(__linux__)
	if (!found) {
		char mac[18];

		if (saiv_host_neigh_mac(ip, mac, sizeof(mac)))
			lws_snprintf(p, lws_ptr_diff_size_t(end, p),
				     ", host neighbour table: nothing for %s",
				     ip);
		else {
			found = saiv_dom_has_mac(dom, mac) == 1;
			lws_snprintf(p, lws_ptr_diff_size_t(end, p),
				     ", host neighbour table: %s is %s", ip,
				     mac);
		}
	}
#endif

	virDomainFree(dom);

	if (!found)
		lwsl_notice("%s: %s isn't %s, libvirt says it has %s\n",
			    __func__, ip, vm->name, seen);

	return found;
}

/* the RAM the basis domain is given, so every VM spawned from it */

static uint64_t
ops_libvirt_plat_ram_kib(struct sai_virt *virt, saiv_plat_t *vp)
{
	unsigned long kib;
	virDomainPtr dom;
	virConnectPtr c;

	c = saiv_libvirt_conn();
	if (!c)
		return 0;

	dom = virDomainLookupByName(c, vp->name);
	if (!dom)
		return 0;

	kib = virDomainGetMaxMemory(dom);
	virDomainFree(dom);

	return kib;
}

#if defined(__linux__)
/*
 * What the VM takes of the host's RAM, without asking libvirt: its qemu's
 * resident anonymous and shared memory, where the guest's RAM is, whichever
 * way the domain has it backed; and the pages its overlay in /dev/shm has.
 */

static void
ops_libvirt_vm_mem(struct sai_virt *virt, saiv_vm_t *vm, uint64_t *ram_kib,
		   uint64_t *disk_kib)
{
	static const char * const keys[] = { "RssAnon", "RssShmem" };
	char path[128];
	uint64_t v[2];
	struct stat st;
	int pid;

	*ram_kib	= 0;
	*disk_kib	= 0;

	pid = saiv_libvirt_qemu_pid(vm->name);
	if (pid > 0) {
		lws_snprintf(path, sizeof(path), "/proc/%d/status", pid);
		if (!saiv_proc_kib(path, keys, v, 2))
			*ram_kib = v[0] + v[1];
	}

	lws_snprintf(path, sizeof(path), "/dev/shm/%s.qcow2", vm->name);
	if (!stat(path, &st))
		/* 512-byte blocks */
		*disk_kib = (uint64_t)st.st_blocks / 2;
}
#endif

const sai_virt_ops_t ops_libvirt = {
	.name = "libvirt",
	.init = ops_libvirt_init,
	.spawn = ops_libvirt_spawn,
	.destroy = ops_libvirt_destroy,
	.alive = ops_libvirt_alive,
	.has_addr = ops_libvirt_has_addr,
	.plat_ram_kib = ops_libvirt_plat_ram_kib,
#if defined(__linux__)
	.vm_mem = ops_libvirt_vm_mem,
#endif
};
