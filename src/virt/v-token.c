/*
 * sai-virt - src/virt/v-token.c
 *
 * Copyright (C) 2019 - 2026 Andy Green <andy@warmcat.com>
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation:
 *  version 2.1 of the License.
 *
 * One event to a VM: see READMEs/README-sai-virt.md, and
 * src/server/s-vm.c for sai-server's side of it.
 *
 * Each VM we spawn gets an id, which says which instance of its name it is,
 * and a token, which is its builder's proof to sai-server that it's that
 * instance.  The builder asks us for the token at /token/<vm> when it starts,
 * before it has run anything from outside, and we know which VM is asking
 * from the address it asks from.  We tell sai-server our VMs' ids, and the
 * tokens their builders have asked for, and it tells us which event each VM
 * is for once it has given it a task.
 *
 * We may be restarted while VMs are running, and carry on with them: what we
 * know of each is kept in our state_dir, as <vm>.token, for the sai-virt
 * after us.  By default that's beside the libvirt backend's overlays in
 * /dev/shm, see SAIV_STATE_DIR.
 */

#include <libwebsockets.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include "v-private.h"

static void
saiv_vm_token_path(const saiv_vm_t *vm, char *path, size_t len)
{
	lws_snprintf(path, len, "%s/%s.token", virt.state_dir, vm->name);
}

/* len random bytes as 2 x len hex chars and a NUL */

static int
saiv_vm_random_hex(char *dest, size_t len)
{
	uint8_t r[SAI_VM_TOKEN_LEN / 2];

	if (len > sizeof(r) ||
	    lws_get_random(virt.context, r, len) != len)
		return 1;

	lws_hex_from_byte_array(r, len, dest, (len * 2) + 1);

	return 0;
}

/*
 * Keep what we know of the VM for a sai-virt that starts while it's running.
 * /dev/shm is anybody's to write in: the file is made new each time, ours
 * alone, and never through a link somebody left there.
 */

void
saiv_vm_token_save(const saiv_vm_t *vm)
{
	char path[256], buf[SAI_VM_TOKEN_LEN + 96];
	size_t n;
	int fd;

	saiv_vm_token_path(vm, path, sizeof(path));
	unlink(path);

	fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
		  0600);
	if (fd < 0) {
		lwsl_err("%s: unable to create %s: errno %d\n", __func__, path,
			 errno);
		return;
	}

	n = (size_t)lws_snprintf(buf, sizeof(buf), "%s\n%s\n%c\n%s\n", vm->id,
				 vm->token, vm->token_issued ? '1' : '0',
				 vm->event);
	if (write(fd, buf, n) != (ssize_t)n)
		lwsl_err("%s: unable to write %s: errno %d\n", __func__, path,
			 errno);

	close(fd);
}

void
saiv_vm_token_forget(const saiv_vm_t *vm)
{
	char path[256];

	saiv_vm_token_path(vm, path, sizeof(path));
	unlink(path);
}

static int
saiv_vm_hex_ok(const char *s, size_t len)
{
	size_t n;

	for (n = 0; n < len; n++)
		if (!((s[n] >= '0' && s[n] <= '9') ||
		      (s[n] >= 'a' && s[n] <= 'f') ||
		      (s[n] >= 'A' && s[n] <= 'F')))
			return 0;

	return !s[len];
}

/*
 * A VM we just spawned: it starts with an id and a token nobody else has,
 * and no event
 */

int
saiv_vm_token_new(saiv_vm_t *vm)
{
	vm->event[0]		= '\0';
	vm->token_issued	= 0;

	if (saiv_vm_random_hex(vm->id, (sizeof(vm->id) - 1) / 2) ||
	    saiv_vm_random_hex(vm->token, SAI_VM_TOKEN_LEN / 2)) {
		lwsl_err("%s: no randomness for %s\n", __func__, vm->name);
		vm->id[0]	= '\0';
		vm->token[0]	= '\0';

		return 1;
	}

	saiv_vm_token_save(vm);

	return 0;
}

/*
 * A VM we found running when we started: what the sai-virt before us knew of
 * it, four lines, its id, its token, whether its builder has the token, and
 * its event if it has one.  If that can't be had, it gets a new id and token:
 * a builder in it that had the old token can't prove itself to sai-server
 * any more, and the VM leaves when its builder gives up.
 */

void
saiv_vm_token_load(saiv_vm_t *vm)
{
	char path[256], buf[SAI_VM_TOKEN_LEN + 96], *line[4], *p;
	struct stat st;
	ssize_t n;
	int fd, i;

	saiv_vm_token_path(vm, path, sizeof(path));

	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		goto fresh;

	if (fstat(fd, &st) || !S_ISREG(st.st_mode) ||
	    st.st_uid != geteuid() || (st.st_mode & 077)) {
		lwsl_warn("%s: %s isn't ours alone, ignoring it\n", __func__,
			  path);
		close(fd);
		goto fresh;
	}

	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		goto fresh;
	buf[n] = '\0';

	p = buf;
	for (i = 0; i < (int)LWS_ARRAY_SIZE(line); i++) {
		char *nl = strchr(p, '\n');

		if (!nl)
			goto fresh;
		*nl = '\0';
		line[i] = p;
		p = nl + 1;
	}

	if (!saiv_vm_hex_ok(line[0], sizeof(vm->id) - 1) ||
	    !saiv_vm_hex_ok(line[1], SAI_VM_TOKEN_LEN) ||
	    (line[2][0] != '0' && line[2][0] != '1') || line[2][1] ||
	    (line[3][0] && !saiv_vm_hex_ok(line[3], sizeof(vm->event) - 1)))
		goto fresh;

	lws_strncpy(vm->id, line[0], sizeof(vm->id));
	lws_strncpy(vm->token, line[1], sizeof(vm->token));
	vm->token_issued = line[2][0] == '1';
	lws_strncpy(vm->event, line[3], sizeof(vm->event));

	return;

fresh:
	lwsl_notice("%s: nothing usable kept for %s, it starts again\n",
		    __func__, vm->name);
	saiv_vm_token_new(vm);
}

/*
 * Tell every sai-server we're connected to the VMs we have now, all of them,
 * so the ones it knew that aren't there any more are gone for it too.  A
 * VM's token goes once its builder has asked for it: until then nothing can
 * use it, and a builder from before tokens, with the fleet's link-key, is
 * taken for what it says it is, as it always was.
 */

void
saiv_vms_tell_server(saiv_server_link_t *g)
{
	struct lwsac *ac = NULL;
	sai_virt_vms_t l;

	if (!g->connected)
		return;

	memset(&l, 0, sizeof(l));
	lws_strncpy(l.host, virt.hostname, sizeof(l.host));

	lws_start_foreach_dll(struct lws_dll2 *, d, virt.plat_owner.head) {
		saiv_plat_t *vp = lws_container_of(d, saiv_plat_t, list);

		lws_start_foreach_dll(struct lws_dll2 *, v, vp->vm_owner.head) {
			saiv_vm_t *vm = lws_container_of(v, saiv_vm_t, list);
			sai_virt_vm_t *e;

			if (!vm->id[0])
				continue;

			e = lwsac_use_zero(&ac, sizeof(*e), 1024);
			if (!e)
				break;

			lws_strncpy(e->name, vm->name, sizeof(e->name));
			lws_strncpy(e->id, vm->id, sizeof(e->id));
			if (vm->token_issued)
				lws_strncpy(e->token, vm->token,
					    sizeof(e->token));
			lws_strncpy(e->event, vm->event, sizeof(e->event));
			lws_dll2_add_tail(&e->list, &l.vms);
		} lws_end_foreach_dll(v);
	} lws_end_foreach_dll(d);

	sai_ss_serialize_queue_helper(g->ss, &g->bl_tx, lsm_schema_virt_vms,
				      LWS_ARRAY_SIZE(lsm_schema_virt_vms), &l);
	lwsac_free(&ac);
}

void
saiv_vms_tell_servers(void)
{
	lws_start_foreach_dll(struct lws_dll2 *, d,
			      virt.sai_server_owner.head) {
		saiv_server_t *s = lws_container_of(d, saiv_server_t, list);

		if (s->ss)
			saiv_vms_tell_server((saiv_server_link_t *)
						lws_ss_to_user_object(s->ss));
	} lws_end_foreach_dll(d);
}

/*
 * sai-server's report says which event each VM is for.  It's by name and id:
 * a report from before it heard of a VM may still have the one of the same
 * name before it, and that one's event is nothing to do with this one.  What
 * a VM is for doesn't change once it's said.
 */

void
saiv_vms_note_events(const sai_platform_pending_tasks_t *pt)
{
	lws_start_foreach_dll(struct lws_dll2 *, p, pt->vms.head) {
		const sai_virt_vm_t *e = lws_container_of(p, sai_virt_vm_t,
							  list);
		saiv_vm_t *vm = saiv_find_vm(e->name);

		if (!vm || !vm->id[0] || strcmp(vm->id, e->id) || !e->event[0])
			continue;

		if (vm->event[0]) {
			if (strcmp(vm->event, e->event))
				lwsl_err("%s: %s is for event %s, sai-server "
					 "says %s\n", __func__, vm->name,
					 vm->event, e->event);
			continue;
		}

		if (!saiv_vm_hex_ok(e->event, sizeof(vm->event) - 1))
			continue;

		lws_strncpy(vm->event, e->event, sizeof(vm->event));
		lwsl_notice("%s: %s is for event %s\n", __func__, vm->name,
			    vm->event);
		saiv_vm_token_save(vm);
	} lws_end_foreach_dll(p);
}
