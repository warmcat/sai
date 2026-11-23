/*
 * sai-virt - src/virt/v-ws-server.c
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

#include "v-private.h"

/*
 * When we connect, we masquerade as a builder/pcon and send our platforms
 */
static lws_ss_state_return_t
saiv_server_tx(void *userobj, lws_ss_tx_ordinal_t ord, uint8_t *buf, size_t *len,
	       int *flags)
{
	saiv_server_link_t *g = (saiv_server_link_t *)userobj;
	lws_ss_state_return_t r;

	r = sai_ss_tx_from_buflist_helper(g->ss, &g->bl_tx, buf, len, flags);
	if (r == LWSSSSRET_OK)
		lwsl_notice("%s: Transmitted %zu bytes (flags=%d)\n", __func__, *len, *flags);
	return r;
}

/*
 * Tear down a VM and forget it.  If the hypervisor didn't confirm it's gone,
 * keep the record, so its name stays reserved and it still counts against
 * max_vms, and try again shortly.  Callers should saiv_try_spawn() after.
 */

static void
saiv_vm_reap(saiv_vm_t *vm, const char *why)
{
	lwsl_notice("%s: %s: %s\n", __func__, vm->name, why);

	/* its overlay is at its biggest now, see v-mem.c */
	saiv_mem_sample(vm);

	if (virt.ops && virt.ops->destroy(&virt, vm)) {
		lwsl_err("%s: %s not confirmed destroyed, retrying in %ds\n",
			 __func__, vm->name,
			 (int)(SAIV_DESTROY_RETRY_US / LWS_US_PER_SEC));
		lws_sul_schedule(virt.context, 0, &vm->sul_destroy,
				 saiv_vm_destroy_cb, SAIV_DESTROY_RETRY_US);
		return;
	}

	lws_sul_cancel(&vm->sul_timeout);
	lws_sul_cancel(&vm->sul_destroy);
	lws_dll2_remove(&vm->list);
	virt.running_vms--;
	saiv_vm_token_forget(vm);
	free(vm);

	/* its token is no good to anybody now */
	saiv_vms_tell_servers();
}

/*
 * Is this a VM name we would generate, ie, "sai-vm-<plat name>-<n>"?
 * If so, return the platform, and its index in *idx.
 */

saiv_plat_t *
saiv_vm_name_is_ours(struct sai_virt *virt, const char *name, int *idx)
{
	char pfx[96];
	size_t n;

	lws_start_foreach_dll(struct lws_dll2 *, d, virt->plat_owner.head) {
		saiv_plat_t *vp = lws_container_of(d, saiv_plat_t, list);
		const char *q;

		n = (size_t)lws_snprintf(pfx, sizeof(pfx), "sai-vm-%s-",
					 vp->name);
		if (strncmp(name, pfx, n) || !name[n])
			continue;

		for (q = name + n; *q >= '0' && *q <= '9'; q++)
			;
		if (!*q && q - (name + n) < 6) {
			*idx = atoi(name + n);
			return vp;
		}
	} lws_end_foreach_dll(d);

	return NULL;
}

/*
 * A VM of ours left running by the sai-virt before us, eg, it was restarted
 * to update it, or it crashed.  Its builder may well be in the middle of a
 * task: destroying the VM would lose it.  Its name says which of our
 * platforms it's for and its index, so we can carry on with it as if we had
 * spawned it.  It may still be booting, so it gets as long to contact us as
 * a VM we just spawned; after that, its builder polling /stay keeps it alive
 * like any other.
 */

int
saiv_vm_adopt(struct sai_virt *virt, saiv_plat_t *vp, const char *name,
		   int idx)
{
	saiv_vm_t *vm;

	lws_start_foreach_dll(struct lws_dll2 *, d, vp->vm_owner.head) {
		vm = lws_container_of(d, saiv_vm_t, list);
		if (vm->vm_index == idx)
			return 1; /* can't happen: we just started */
	} lws_end_foreach_dll(d);

	vm = malloc(sizeof(*vm));
	if (!vm)
		return 1;

	memset(vm, 0, sizeof(*vm));
	vm->plat = vp;
	vm->vm_index = idx;
	lws_strncpy(vm->name, name, sizeof(vm->name));
	lws_dll2_add_tail(&vm->list, &vp->vm_owner);
	virt->running_vms++;

	/* which instance it is, and what it's for, as we left it */
	saiv_vm_token_load(vm);

	lws_sul_schedule(virt->context, 0, &vm->sul_timeout,
			 saiv_vm_timeout_cb, SAIV_VM_FIRST_CONTACT_US);

	lwsl_notice("%s: carrying on with running VM %s\n", __func__, name);

	return 0;
}

void
saiv_vm_destroy_cb(lws_sorted_usec_list_t *sul)
{
	saiv_vm_t *vm = lws_container_of(sul, saiv_vm_t, sul_destroy);

	saiv_vm_reap(vm, "delayed destruction executing");
	saiv_try_spawn();
}

/*
 * Was our event loop stopped for a while, so our timers are only now firing,
 * long after they were due?
 *
 * Anything that stops us, eg, the host being so short of memory that it can't
 * run us, or a call into the hypervisor that doesn't come back, stops us
 * answering our VMs' builders' /stay polls too.  The VMs themselves may have
 * been fine all along, building and talking to sai-server, and when we run
 * again every one of them looks as if it stopped polling: we once destroyed
 * all seven running VMs within six seconds of getting going again, losing the
 * tasks in them, for nothing that was their fault.
 *
 * sul_watch runs every 15s, so if it's overdue by much, we weren't running.
 * Our timers fire in the order they were due, so the watch, due at most 15s
 * after we stopped, is noticed overdue before the VMs' timeouts are, which
 * are due at least the 70s or so left of their 90s after their last /stay.
 * The watch itself asks the hypervisor about each VM, and may be what got
 * stuck: then it's on time, but takes long, see saiv_watch_cb().
 */

static void
saiv_stalled(lws_usec_t now, lws_usec_t for_us)
{
	lwsl_warn("%s: we were stopped for at least %ds: VMs get %ds from now "
		  "to be heard from before they're given up on\n", __func__,
		  (int)(for_us / LWS_US_PER_SEC),
		  (int)(SAIV_VM_STAY_TIMEOUT_US / LWS_US_PER_SEC));

	virt.stalled_us = now;
}

static void
saiv_note_stall(lws_usec_t now)
{
	if (!virt.watch_due_us || now < virt.watch_due_us + SAIV_STALL_US)
		return;

	saiv_stalled(now, now - virt.watch_due_us);
	/* until the watch is scheduled again */
	virt.watch_due_us = 0;
}

void
saiv_vm_timeout_cb(lws_sorted_usec_list_t *sul)
{
	saiv_vm_t *vm = lws_container_of(sul, saiv_vm_t, sul_timeout);
	lws_usec_t now = lws_now_usecs();

	saiv_note_stall(now);

	/*
	 * We haven't been listening for a whole /stay timeout since we were
	 * stopped: its builder may have been polling the whole time.  It
	 * gets that long from now, once: after that, the stall is long
	 * enough ago that it doesn't get it again.
	 */
	if (virt.stalled_us &&
	    now - virt.stalled_us < SAIV_VM_STAY_TIMEOUT_US) {
		lwsl_notice("%s: %s: not heard from, but we weren't running to "
			    "hear it, giving it %ds\n", __func__, vm->name,
			    (int)(SAIV_VM_STAY_TIMEOUT_US / LWS_US_PER_SEC));
		lws_sul_schedule(virt.context, 0, &vm->sul_timeout,
				 saiv_vm_timeout_cb, SAIV_VM_STAY_TIMEOUT_US);
		return;
	}

	lwsl_err("%s: VM %s timed out, purging\n", __func__, vm->name);

	saiv_vm_reap(vm, "timed out");
	saiv_try_spawn();
}

/*
 * Periodically check the VMs we think we have still exist and can make
 * progress, so we notice ones that died or got stuck without telling us.
 *
 * sai-server only sends us pending tasks when they change, so this is also
 * what retries spawning after a failure.
 */

void
saiv_watch_schedule(void)
{
	virt.watch_due_us = lws_now_usecs() + SAIV_WATCH_INTERVAL_US;
	lws_sul_schedule(virt.context, 0, &virt.sul_watch, saiv_watch_cb,
			 SAIV_WATCH_INTERVAL_US);
}

void
saiv_watch_cb(lws_sorted_usec_list_t *sul)
{
	lws_usec_t start = lws_now_usecs(), now;

	saiv_note_stall(start);

	if (virt.ops && virt.ops->alive) {
		lws_start_foreach_dll(struct lws_dll2 *, d, virt.plat_owner.head) {
			saiv_plat_t *vp = lws_container_of(d, saiv_plat_t, list);

			lws_start_foreach_dll_safe(struct lws_dll2 *, v, v1,
						   vp->vm_owner.head) {
				saiv_vm_t *vm = lws_container_of(v, saiv_vm_t, list);

				if (!virt.ops->alive(&virt, vm))
					saiv_vm_reap(vm, "domain is gone or stuck");
				else
					saiv_mem_sample(vm);
			} lws_end_foreach_dll_safe(v, v1);
		} lws_end_foreach_dll(d);
	}

	saiv_try_spawn();

	/* if we were stuck in here, the VMs' timeouts are only firing now */
	now = lws_now_usecs();
	if (now - start >= SAIV_STALL_US)
		saiv_stalled(now, now - start);

	saiv_watch_schedule();
}

/*
 * sai-server lists the builders, "host.platform", that have work bound to them
 * for the platform.  Our VMs' builders take the VM name as their host.
 */

static int
saiv_vm_is_busy(const saiv_vm_t *vm, const sai_platform_pending_task_t *t)
{
	size_t n = strlen(vm->name);

	lws_start_foreach_dll(struct lws_dll2 *, p, t->busy.head) {
		const sai_busy_builder_t *bb = lws_container_of(p,
						sai_busy_builder_t, list);

		if (!strncmp(bb->name, vm->name, n) && bb->name[n] == '.')
			return 1;

	} lws_end_foreach_dll(p);

	return 0;
}

/* one basis VM's builder, so every VM from it, may offer several platforms */

static int
saiv_plat_offers(const saiv_plat_t *vp, const char *platform)
{
	int n;

	for (n = 0; n < vp->count_platforms; n++)
		if (!strcmp(vp->platforms[n], platform))
			return 1;

	return 0;
}

/*
 * A VM that asks to be destroyed without sai-server ever having listed its
 * builder as having work, while there are still unmet tasks for its platform,
 * got nothing from being spawned, and the next one from the same basis VM
 * won't do any better while whatever stopped it is still so: a builder in
 * the image refusing the pending tasks for their memory had eight fedora44
 * VMs booting, refusing, leaving and being replaced, a thousand boots an
 * hour, since the demand they never met was still there each time one left.
 *
 * So it holds its platform back from being spawned for, for 30s the first time and
 * twice as long each round after, up to 15 minutes: the VMs of a round all
 * leave within a few seconds of each other, and count once.  The first VM
 * of the platform seen with work ends it.  A platform held back just isn't
 * spawned for: the watch retries every 15s, so the hold ending is noticed by
 * itself.
 *
 * A VM that leaves empty with nothing left unmet for its platform did
 * nothing wrong: the work was cancelled, or another builder took it while
 * this one booted.  That doesn't count.
 */

static int
saiv_plat_has_unmet(const saiv_plat_t *vp)
{
	const sai_platform_pending_tasks_t *pt = virt.pending_tasks;

	if (!pt)
		return 0;

	lws_start_foreach_dll(struct lws_dll2 *, p, pt->tasks.head) {
		const sai_platform_pending_task_t *t = lws_container_of(p,
					sai_platform_pending_task_t, list);

		if (t->unmet && saiv_plat_offers(vp, t->plat))
			return 1;
	} lws_end_foreach_dll(p);

	return 0;
}

void
saiv_vm_left_empty(saiv_vm_t *vm)
{
	saiv_plat_t *vp = vm->plat;
	lws_usec_t hold = SAIV_LEFT_EMPTY_HOLD_US, now = lws_now_usecs();
	int n;

	if (vm->had_work) {
		vp->left_empty = 0;
		vp->hold_until_us = 0;
		return;
	}

	if (!saiv_plat_has_unmet(vp))
		return;

	/* another of the round that's already holding it */
	if (vp->hold_until_us && now < vp->hold_until_us)
		return;

	vp->left_empty++;
	for (n = 1; n < vp->left_empty && hold < SAIV_LEFT_EMPTY_HOLD_MAX_US; n++)
		hold *= 2;
	if (hold > SAIV_LEFT_EMPTY_HOLD_MAX_US)
		hold = SAIV_LEFT_EMPTY_HOLD_MAX_US;

	vp->hold_until_us = now + hold;

	lwsl_notice("%s: %s left without ever having work, with tasks for %s "
		    "still unmet, round %d: not spawning another for it for "
		    "%ds\n", __func__, vm->name, vp->name, vp->left_empty,
		    (int)(hold / LWS_US_PER_SEC));
}

/*
 * Note which of our VMs sai-server's report lists as having work, for when
 * they leave.  A report can catch the moment between a task being offered to
 * a builder, which binds it, and its refusal, which unbinds it: that only
 * ends a hold early, for one more spawn.
 */

static void
saiv_note_vms_with_work(const sai_platform_pending_tasks_t *pt)
{
	lws_start_foreach_dll(struct lws_dll2 *, p, pt->tasks.head) {
		const sai_platform_pending_task_t *t = lws_container_of(p,
					sai_platform_pending_task_t, list);
		saiv_plat_t *vp = NULL;

		lws_start_foreach_dll(struct lws_dll2 *, d, virt.plat_owner.head) {
			saiv_plat_t *vp1 = lws_container_of(d, saiv_plat_t, list);

			if (saiv_plat_offers(vp1, t->plat)) {
				vp = vp1;
				break;
			}
		} lws_end_foreach_dll(d);

		if (!vp)
			continue;

		lws_start_foreach_dll(struct lws_dll2 *, v, vp->vm_owner.head) {
			saiv_vm_t *vm = lws_container_of(v, saiv_vm_t, list);

			if (vm->had_work || !saiv_vm_is_busy(vm, t))
				continue;

			vm->had_work = 1;
			if (vp->left_empty) {
				lwsl_notice("%s: %s has work: %s spawns again\n",
					    __func__, vm->name, vp->name);
				vp->left_empty = 0;
				vp->hold_until_us = 0;
			}
		} lws_end_foreach_dll(v);
	} lws_end_foreach_dll(p);
}

/*
 * How many more VMs the pending task entry wants from us, and for which of our
 * platforms.
 *
 * The unmet tasks are the ones no builder has taken yet.  Our VMs that aren't
 * busy, because they're still booting or are up but idle, are about to take
 * them, so we only need more VMs for the rest.  Our busy VMs won't be taking
 * any, however long the work they already have takes.
 *
 * A VM offering several platforms is busy, or not, for each of them apart:
 * its builder takes tasks for each platform with instances of its own.
 */

static int
saiv_plat_demand(const sai_platform_pending_task_t *t, saiv_plat_t **pvp)
{
	int uncommitted = 0, need = 0, attributed = 0;

	*pvp = NULL;

	lws_start_foreach_dll(struct lws_dll2 *, d, virt.plat_owner.head) {
		saiv_plat_t *vp = lws_container_of(d, saiv_plat_t, list);

		if (saiv_plat_offers(vp, t->plat)) {
			*pvp = vp;
			break;
		}
	} lws_end_foreach_dll(d);

	if (!*pvp)
		return 0;

	/* its last VMs left without having work: not another one yet */
	if ((*pvp)->hold_until_us &&
	    lws_now_usecs() < (*pvp)->hold_until_us)
		return 0;

	if (!t->events.head) {
		/* a sai-server from before it said whose the tasks are */
		lws_start_foreach_dll(struct lws_dll2 *, v,
				      (*pvp)->vm_owner.head) {
			saiv_vm_t *vm = lws_container_of(v, saiv_vm_t, list);

			if (!saiv_vm_is_busy(vm, t))
				uncommitted++;

		} lws_end_foreach_dll(v);

		return (int)t->unmet - uncommitted;
	}

	/*
	 * A VM is for one event once sai-server has given it a task, see
	 * v-token.c, so one that's free only takes what's unmet of its own
	 * event.  One that has no event yet takes anything.
	 */

	lws_start_foreach_dll(struct lws_dll2 *, e, t->events.head) {
		const sai_pending_event_t *pe = lws_container_of(e,
						sai_pending_event_t, list);
		int theirs = 0;

		lws_start_foreach_dll(struct lws_dll2 *, v,
				      (*pvp)->vm_owner.head) {
			saiv_vm_t *vm = lws_container_of(v, saiv_vm_t, list);

			if (!saiv_vm_is_busy(vm, t) &&
			    !strcmp(vm->event, pe->event))
				theirs++;

		} lws_end_foreach_dll(v);

		attributed += (int)pe->unmet;
		if ((int)pe->unmet > theirs)
			need += (int)pe->unmet - theirs;
	} lws_end_foreach_dll(e);

	/* what's unmet and isn't any event's: idle tasks, shells */
	if ((int)t->unmet > attributed)
		need += (int)t->unmet - attributed;

	lws_start_foreach_dll(struct lws_dll2 *, v, (*pvp)->vm_owner.head) {
		saiv_vm_t *vm = lws_container_of(v, saiv_vm_t, list);

		if (!saiv_vm_is_busy(vm, t) && !vm->event[0])
			uncommitted++;

	} lws_end_foreach_dll(v);

	return need - uncommitted;
}

/* if any of the pending task entries wants another VM of the platform */

static int
saiv_plat_wants(const sai_platform_pending_tasks_t *pt, const saiv_plat_t *vp)
{
	lws_start_foreach_dll(struct lws_dll2 *, p, pt->tasks.head) {
		const sai_platform_pending_task_t *t = lws_container_of(p,
					sai_platform_pending_task_t, list);
		saiv_plat_t *found_vp;

		if (saiv_plat_demand(t, &found_vp) > 0 && found_vp == vp)
			return 1;

	} lws_end_foreach_dll(p);

	return 0;
}

static void
saiv_spawn_cb(lws_sorted_usec_list_t *sul)
{
	saiv_try_spawn();
}

/*
 * Which platform gets the next free slot.
 *
 * The slots are shared out between the platforms that want VMs: the one with
 * the fewest VMs gets the slot, and between ones with as many, the one that
 * was spawned for longest ago, so platforms wanting VMs at the same time take
 * slots in turn.  How much more a platform wants doesn't matter, only that it
 * wants more: eight fedora tasks don't outweigh one freebsd task.
 *
 * Demand doesn't all arrive at once though: sai-server tells us about the
 * fedora tasks of an event a moment before its ubuntu and freebsd ones, and a
 * VM, once it has a task, keeps its slot for as long as its event has work
 * for it.  Filling every slot with fedora the moment we hear about it would
 * leave the others waiting for whole fedora builds to finish.
 *
 * So a platform with no VMs gets a free slot at once, but one that already has
 * VMs waits, since its own last spawn, spawn_spread seconds for each VM the
 * host is running: a little longer for each slot that's taken, giving demand
 * for the other platforms a chance to turn up while there are still slots for
 * it.  A VM that's booting already takes some of its platform's tasks, and,
 * with several builder instances, it may take all of them, so the wait often
 * also saves spawning a VM that would have had nothing to do.
 */

void
saiv_try_spawn(void)
{
	sai_platform_pending_tasks_t *pt = virt.pending_tasks;
	lws_usec_t spread = (lws_usec_t)virt.spawn_spread_s * LWS_US_PER_SEC;

	if (!pt || !pt->tasks.head || !virt.ops)
		return;

	while (virt.running_vms < virt.max_vms) {
		lws_usec_t now = lws_now_usecs(), next = 0;
		saiv_plat_t *winner = NULL;
		saiv_vm_t *vm;
		int i;

		lws_start_foreach_dll(struct lws_dll2 *, d, virt.plat_owner.head) {
			saiv_plat_t *vp = lws_container_of(d, saiv_plat_t, list);

			if (!saiv_plat_wants(pt, vp))
				continue;

			if (vp->vm_owner.count) {
				lws_usec_t due = vp->last_spawn_us +
					(lws_usec_t)virt.running_vms * spread;

				if (now < due) {
					if (!next || due < next)
						next = due;
					continue;
				}
			}

			if (!winner ||
			    vp->vm_owner.count < winner->vm_owner.count ||
			    (vp->vm_owner.count == winner->vm_owner.count &&
			     vp->last_spawn_us < winner->last_spawn_us))
				winner = vp;

		} lws_end_foreach_dll(d);

		if (!winner) {
			if (next)
				lws_sul_schedule(virt.context, 0, &virt.sul_spawn,
						 saiv_spawn_cb, next - now);
			break;
		}

		/*
		 * A slot isn't enough: the host must have the memory for it,
		 * as well as for what the VMs it has will still take, see
		 * v-mem.c.  It keeps its turn: the next of our VMs to go, or
		 * the watch, tries again.
		 */
		if (!saiv_mem_fits(winner))
			break;

		lwsl_notice("%s: Picked platform %s (%d VMs of its own, %d of "
			    "%d slots taken)\n", __func__, winner->name,
			    (int)winner->vm_owner.count, virt.running_vms,
			    virt.max_vms);

		vm = malloc(sizeof(*vm));
		if (!vm)
			break; /* OOM: don't spin */

		memset(vm, 0, sizeof(*vm));
		vm->plat = winner;

		/* Find lowest unused index */
		for (i = 0; i < virt.max_vms; i++) {
			int used = 0;

			lws_start_foreach_dll(struct lws_dll2 *, d,
					      winner->vm_owner.head) {
				saiv_vm_t *v = lws_container_of(d, saiv_vm_t, list);

				if (v->vm_index == i) {
					used = 1;
					break;
				}
			} lws_end_foreach_dll(d);
			if (!used)
				break;
		}
		vm->vm_index = i;

		lws_snprintf(vm->name, sizeof(vm->name), "sai-vm-%s-%d",
			     winner->name, vm->vm_index);
		lws_dll2_add_tail(&vm->list, &winner->vm_owner);

		virt.running_vms++;
		/* which instance of the name it is, see v-token.c */
		saiv_vm_token_new(vm);
		if (virt.ops->spawn(&virt, vm)) {
			/* saiv_watch_cb() will try again */
			lwsl_err("%s: Failed to spawn VM %s\n", __func__, vm->name);
			lws_dll2_remove(&vm->list);
			saiv_vm_token_forget(vm);
			free(vm);
			virt.running_vms--;
			break;
		}

		winner->last_spawn_us = now;
		saiv_vms_tell_servers();

		/* Clean up if it never connects and terminates itself */
		lws_sul_schedule(virt.context, 0, &vm->sul_timeout,
				 saiv_vm_timeout_cb, SAIV_VM_FIRST_CONTACT_US);
	}
}


static lws_ss_state_return_t
saiv_server_rx(void *userobj, const uint8_t *buf, size_t len, int flags)
{
	saiv_server_link_t *g = (saiv_server_link_t *)userobj;
	int m;

	/*
	 * sai-server sends each JSON message, usually
	 * com.warmcat.sai.power.pending_tasks, as one ws message.  lws hands
	 * it to us in pieces of at most the context's pt_serv_buf_size, so
	 * the parse carries on across the pieces, like the builder's does.
	 */

	if (flags & LWSSS_FLAG_SOM) {
		lwsac_free(&g->a.ac);
		memset(&g->a, 0, sizeof(g->a));
		g->a.map_st[0]		= lsm_schema_pending_tasks;
		g->a.map_entries_st[0]	= LWS_ARRAY_SIZE(lsm_schema_pending_tasks);
		g->a.map_st[1]		= lsm_schema_stay;
		g->a.map_entries_st[1]	= LWS_ARRAY_SIZE(lsm_schema_stay);
		g->a.ac_block_size	= 512;

		lws_struct_json_init_parse(&g->ctx, NULL, &g->a);
		g->parsing = 1;
	}

	if (!g->parsing)
		/* the rest of a message we already gave up on */
		return LWSSSSRET_OK;

	m = lejp_parse(&g->ctx, buf, (int)len);
	if (m == LEJP_CONTINUE) {
		if (!(flags & LWSSS_FLAG_EOM))
			return LWSSSSRET_OK;

		lwsl_err("%s: JSON incomplete at end of message\n", __func__);
		m = LEJP_REJECT_UNKNOWN;
	}

	g->parsing = 0;

	if (m < 0) {
		lwsl_err("%s: JSON decode failed '%s'\n", __func__,
			 lejp_error_to_string(m));
		lwsac_free(&g->a.ac);
		return LWSSSSRET_OK;
	}

	if (!g->a.dest) {
		lwsac_free(&g->a.ac);
		return LWSSSSRET_OK;
	}

	if (g->a.top_schema_index == 1) {
		sai_stay_t *stay = (sai_stay_t *)g->a.dest;
		lwsl_notice("%s: Received stay request for platform %s (stay_on=%d)\n", 
			    __func__, stay->builder_name, stay->stay_on);
		/* In Maintenance Mode, we boot the template RW instead of a transient clone */
		/* For this skeleton we'll just mock log it */
		lwsl_notice("%s: Maintenance Mode %s for %s\n", __func__, 
			    stay->stay_on ? "ENABLED (booting RW)" : "DISABLED (destroying)", 
			    stay->builder_name);
	} else if (g->a.top_schema_index == 0) {
		sai_platform_pending_tasks_t *pt = (sai_platform_pending_tasks_t *)g->a.dest;
		// lwsl_notice("%s: Pending tasks for pcons: %s\n", __func__, pt->pcons);

		if (virt.pending_tasks_ac)
			lwsac_free(&virt.pending_tasks_ac);

		/* the report lives in the parse's ac until the next one */
		virt.pending_tasks_ac = g->a.ac;
		virt.pending_tasks = pt;
		g->a.ac = NULL;

		saiv_note_vms_with_work(pt);
		saiv_vms_note_events(pt);
		saiv_try_spawn();
	}

	lwsac_free(&g->a.ac);

	return LWSSSSRET_OK;
}

static lws_ss_state_return_t
saiv_server_state(void *userobj, void *sh, lws_ss_constate_t state,
		  lws_ss_tx_ordinal_t ack)
{
	saiv_server_link_t *g = (saiv_server_link_t *)userobj;
	struct lwsac *ac = NULL;

	switch (state) {
	case LWSSSCS_CREATING:
	{
		saiv_server_t *srv = (saiv_server_t *)g->opaque_data;
		lwsl_notice("%s: CREATING (url: %s)\n", __func__, srv->url);
		if (lws_ss_set_metadata(g->ss, "url", srv->url, strlen(srv->url)))
			return LWSSSSRET_DESTROY_ME;
		break;
	}

	case LWSSSCS_CONNECTED:
		lwsl_notice("%s: Connected to sai-server\n", __func__);

		/*
		 * sai-server refuses to process anything from us until we
		 * prove the fleet link secret, so it has to be the first
		 * message on the (re)connection.
		 */
		{
			uint8_t abuf[LWS_PRE + 256];
			size_t al;

			if (!virt.link_key)
				lwsl_err("%s: no link-key in conf, sai-server "
					 "will refuse us\n", __func__);

			al = (size_t)lws_snprintf((char *)abuf + LWS_PRE,
					sizeof(abuf) - LWS_PRE,
					"{\"schema\":\"" SAI_LINKAUTH_SCHEMA
					"\",\"secret\":\"%s\"}",
					virt.link_key ? virt.link_key : "");

			sai_ss_queue_frag_on_buflist_REQUIRES_LWS_PRE(g->ss,
					&g->bl_tx, abuf + LWS_PRE, al,
					LWSSS_FLAG_SOM | LWSSS_FLAG_EOM);
		}

		sai_power_managed_builders_t pmb;
		memset(&pmb, 0, sizeof(pmb));

		/* Register ourselves as the power controller */
		sai_power_controller_t *pc = lwsac_use_zero(&ac, sizeof(*pc), 512);
		if (pc) {
			lws_strncpy(pc->name, virt.hostname, sizeof(pc->name));
			lws_strncpy(pc->type, "virt", sizeof(pc->type));
			pc->on = 1;
			lws_dll2_add_tail(&pc->list, &pmb.power_controllers);

			/*
			 * Register our platforms as the "builders" we manage,
			 * every one each basis VM offers
			 */
			lws_start_foreach_dll(struct lws_dll2 *, d, virt.plat_owner.head) {
				saiv_plat_t *vp = lws_container_of(d, saiv_plat_t, list);
				int n;

				for (n = 0; n < vp->count_platforms; n++) {
					sai_controlled_builder_t *c =
						lwsac_use_zero(&ac, sizeof(*c), 512);

					if (!c)
						break;
					lws_strncpy(c->name, vp->platforms[n],
						    sizeof(c->name));
					lws_dll2_add_tail(&c->list,
						&pc->controlled_builders_owner);
				}
			} lws_end_foreach_dll(d);
		}

		sai_ss_serialize_queue_helper(g->ss, &g->bl_tx,
					      lsm_schema_power_managed_builders,
					      LWS_ARRAY_SIZE(lsm_schema_power_managed_builders),
					      &pmb);
		lwsac_free(&ac);

		/* and the VMs we have, see v-token.c */
		g->connected = 1;
		saiv_vms_tell_server(g);
		break;

	case LWSSSCS_DISCONNECTED:
		lwsl_notice("%s: Disconnected\n", __func__);
		g->connected = 0;
		lws_buflist_destroy_all_segments(&g->bl_tx);
		/* a message cut off by the disconnection is not coming back */
		lwsac_free(&g->a.ac);
		g->parsing = 0;
		break;

	case LWSSSCS_DESTROYING:
		lws_buflist_destroy_all_segments(&g->bl_tx);
		lwsac_free(&g->a.ac);
		break;

	default:
		break;
	}

	return LWSSSSRET_OK;
}

const lws_ss_info_t ssi_saiv_server_link_t = {
	.handle_offset		= offsetof(saiv_server_link_t, ss),
	.opaque_user_data_offset = offsetof(saiv_server_link_t, opaque_data),
	.rx			= saiv_server_rx,
	.tx			= saiv_server_tx,
	.state			= saiv_server_state,
	.user_alloc		= sizeof(saiv_server_link_t),
	.streamtype		= "sai_power_client"
};
