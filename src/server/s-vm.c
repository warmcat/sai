/*
 * Sai server - src/server/s-vm.c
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
 * One event to a VM: see READMEs/README-sai-virt.md.
 *
 * A VM sai-virt spawns may build as many tasks as it likes from one event,
 * and none from any other: what an event runs in a VM is whatever was pushed,
 * and it mustn't be able to leave something behind for another event's build
 * to pick up.  The builder in the VM can't be what holds it to that, since it
 * runs as the same user as the build steps and is theirs to subvert.  So it's
 * held here.
 *
 * sai-virt, on the virt host, gives each instance of a VM a token of its own
 * and tells us it, on its /power link, which only the fleet's link-key gets.
 * The VM's builder proves who it is with that token in place of the link-key,
 * so what a link authenticated that way may do is what that one VM may do:
 * register platforms under the VM's own name, and be given tasks from the
 * event of the first task we give it.  sai-virt destroys the VM and stops
 * listing its token, and the next VM of the same name gets another, so
 * nothing carries over.
 *
 * A VM image whose builder conf still has the fleet's link-key can use it and
 * be anything, as any builder with the link-key can: an image that's to be
 * held to this has no link-key in it, see the README.
 */

#include <libwebsockets.h>
#include <string.h>

#include "s-private.h"

/* the most VMs we'll hear about from one sai-virt */
#define SAIS_VMS_MAX			256

static int
sais_vm_str_ok(const char *s, size_t max, char hex_only)
{
	size_t n;

	for (n = 0; s[n]; n++) {
		if (n >= max)
			return 0;
		if ((s[n] >= '0' && s[n] <= '9') ||
		    (s[n] >= 'a' && s[n] <= 'f') ||
		    (s[n] >= 'A' && s[n] <= 'F'))
			continue;
		if (hex_only)
			return 0;
		if (!((s[n] >= 'a' && s[n] <= 'z') ||
		      (s[n] >= 'A' && s[n] <= 'Z') ||
		      s[n] == '-' || s[n] == '_' || s[n] == '.'))
			return 0;
	}

	return 1;
}

/* every one is compared, so how long it takes says nothing of which matched */

sai_virt_vm_t *
sais_vm_by_token(struct vhd *vhd, const char *token)
{
	size_t len = strlen(token);
	sai_virt_vm_t *found = NULL;

	if (len != SAI_VM_TOKEN_LEN)
		return NULL;

	lws_start_foreach_dll(struct lws_dll2 *, p, vhd->vms.head) {
		sai_virt_vm_t *vm = lws_container_of(p, sai_virt_vm_t, list);

		if (strlen(vm->token) == len &&
		    !lws_timingsafe_bcmp(vm->token, token, (uint32_t)len))
			found = vm;
	} lws_end_foreach_dll(p);

	return found;
}

static sai_virt_vm_t *
sais_vm_by_name(struct vhd *vhd, const char *name)
{
	lws_start_foreach_dll(struct lws_dll2 *, p, vhd->vms.head) {
		sai_virt_vm_t *vm = lws_container_of(p, sai_virt_vm_t, list);

		if (!strcmp(vm->name, name))
			return vm;
	} lws_end_foreach_dll(p);

	return NULL;
}

/* is name what a builder in the VM would call one of its platforms? */

static int
sais_vm_name_is_of(const sai_virt_vm_t *vm, const char *name)
{
	size_t l = strlen(vm->name);

	return !strncmp(name, vm->name, l) && name[l] == '.' && name[l + 1];
}

/*
 * A builder link is registering a platform: may it have that name?  token is
 * what the link authenticated with if that was a VM's token, or "" for the
 * fleet's link-key.
 *
 * A builder names each of its platforms with its host name, a dot, and what
 * its conf calls the platform, which needn't be the platform itself.  A VM is
 * named for what it runs, so its name may have dots in too, as
 * sai-vm-freebsd15.0-0 does: there's no telling from the name alone where the
 * host ends.  So the name isn't taken apart, it's checked against the VM's.
 *
 * A link that came in on a VM's token is that VM and nothing else.  And the
 * names of a VM whose builder has a token are only for the link that has the
 * token, so nothing else can take one and be given what the VM's event
 * shouldn't share.
 */

int
sais_vm_plat_name_ok(struct vhd *vhd, const char *token, const char *name)
{
	sai_virt_vm_t *vm;

	if (token[0]) {
		vm = sais_vm_by_token(vhd, token);
		if (!vm) {
			lwsl_notice("%s: %s: its VM is gone\n", __func__, name);
			return 0;
		}
		if (!sais_vm_name_is_of(vm, name)) {
			lwsl_warn("%s: VM %s tried to register as %s\n",
				  __func__, vm->name, name);
			return 0;
		}

		return 1;
	}

	lws_start_foreach_dll(struct lws_dll2 *, p, vhd->vms.head) {
		vm = lws_container_of(p, sai_virt_vm_t, list);

		if (vm->token[0] && sais_vm_name_is_of(vm, name)) {
			lwsl_warn("%s: %s is a VM whose builder has a token of "
				  "its own, and this link didn't use it\n",
				  __func__, name);
			return 0;
		}
	} lws_end_foreach_dll(p);

	return 1;
}

/*
 * The VM a builder platform is in, or NULL if it isn't in one we hold to an
 * event.  *gone is set if it was in one that sai-virt no longer lists: it's
 * given nothing more.
 */

sai_virt_vm_t *
sais_vm_of_plat(struct vhd *vhd, const sai_plat_t *sp, char *gone)
{
	sai_virt_vm_t *vm;

	*gone = 0;
	if (!sp->vm_token[0])
		return NULL;

	vm = sais_vm_by_token(vhd, sp->vm_token);
	if (!vm)
		*gone = 1;

	return vm;
}

/*
 * The VM was just given its first task: from now on it's for that task's
 * event, whose uuid the task's starts with.  sai-virt is told, so it knows
 * what the VM can still be useful for.
 */

void
sais_vm_bind(struct vhd *vhd, sai_virt_vm_t *vm, const char *task_uuid)
{
	if (vm->event[0] || strlen(task_uuid) < 32)
		return;

	lws_strnncpy(vm->event, task_uuid, 32, sizeof(vm->event));
	lwsl_notice("%s: VM %s is for event %s from now on\n", __func__,
		    vm->name, vm->event);

	sais_platforms_with_tasks_pending(vhd);
}

/*
 * sai-virt told us the VMs it has now, all of them: com.warmcat.sai.virt.vms.
 * The ones of its we knew that aren't among them are gone.  One whose id
 * changed is another instance with the same name, and starts again with
 * whatever sai-virt says of it.  One we know keeps the event we have for it;
 * if we have none, because we restarted, sai-virt's memory of what we told it
 * is what it's for.
 */

int
sais_vm_list_rx(struct vhd *vhd, const sai_virt_vms_t *l)
{
	int n = 0;

	if (!l->host[0] || !sais_vm_str_ok(l->host, sizeof(l->host) - 1, 0)) {
		lwsl_warn("%s: unusable sai-virt host name\n", __func__);
		return 1;
	}

	lws_start_foreach_dll_safe(struct lws_dll2 *, p, p1, vhd->vms.head) {
		sai_virt_vm_t *vm = lws_container_of(p, sai_virt_vm_t, list);
		char listed = 0;

		if (strcmp(vm->host, l->host))
			continue;

		lws_start_foreach_dll(struct lws_dll2 *, q, l->vms.head) {
			const sai_virt_vm_t *v = lws_container_of(q,
						sai_virt_vm_t, list);

			if (!strcmp(v->name, vm->name)) {
				listed = 1;
				break;
			}
		} lws_end_foreach_dll(q);

		if (listed)
			continue;

		lwsl_notice("%s: VM %s on %s is gone\n", __func__, vm->name,
			    vm->host);
		lws_dll2_remove(&vm->list);
		free(vm);
	} lws_end_foreach_dll_safe(p, p1);

	lws_start_foreach_dll(struct lws_dll2 *, q, l->vms.head) {
		const sai_virt_vm_t *v = lws_container_of(q, sai_virt_vm_t,
							  list);
		sai_virt_vm_t *vm;

		if (++n > SAIS_VMS_MAX)
			break;

		if (!v->name[0] ||
		    !sais_vm_str_ok(v->name, sizeof(v->name) - 1, 0) ||
		    !v->id[0] || !sais_vm_str_ok(v->id, sizeof(v->id) - 1, 1) ||
		    (v->token[0] && (strlen(v->token) != SAI_VM_TOKEN_LEN ||
				     !sais_vm_str_ok(v->token,
						     SAI_VM_TOKEN_LEN, 1))) ||
		    (v->event[0] && (strlen(v->event) != 32 ||
				     !sais_vm_str_ok(v->event, 32, 1)))) {
			lwsl_warn("%s: ignoring unusable VM entry from %s\n",
				  __func__, l->host);
			continue;
		}

		vm = sais_vm_by_name(vhd, v->name);
		if (vm && strcmp(vm->host, l->host)) {
			/* VM names carry their virt host's platform and index */
			lwsl_warn("%s: %s lists VM %s, which %s has\n",
				  __func__, l->host, v->name, vm->host);
			continue;
		}

		if (!vm) {
			vm = malloc(sizeof(*vm));
			if (!vm)
				return 1;
			memset(vm, 0, sizeof(*vm));
			lws_strncpy(vm->name, v->name, sizeof(vm->name));
			lws_strncpy(vm->host, l->host, sizeof(vm->host));
			lws_dll2_add_tail(&vm->list, &vhd->vms);
		}

		if (strcmp(vm->id, v->id)) {
			lws_strncpy(vm->id, v->id, sizeof(vm->id));
			lws_strncpy(vm->event, v->event, sizeof(vm->event));
		} else
			if (!vm->event[0])
				lws_strncpy(vm->event, v->event,
					    sizeof(vm->event));

		/* it has one from when its builder first asks sai-virt */
		lws_strncpy(vm->token, v->token, sizeof(vm->token));
	} lws_end_foreach_dll(q);

	/* what the VMs are for goes back in the next report */
	sais_platforms_with_tasks_pending(vhd);

	return 0;
}

void
sais_vm_destroy(struct vhd *vhd)
{
	lws_start_foreach_dll_safe(struct lws_dll2 *, p, p1, vhd->vms.head) {
		sai_virt_vm_t *vm = lws_container_of(p, sai_virt_vm_t, list);

		lws_dll2_remove(&vm->list);
		free(vm);
	} lws_end_foreach_dll_safe(p, p1);
}
