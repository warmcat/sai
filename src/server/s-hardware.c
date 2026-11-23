/*
 * sai-server - builder hardware groups
 *
 * Copyright (C) 2019 - 2025 Andy Green <andy@warmcat.com>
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
 * sai-server sees builder platforms, but what runs on a platform takes cpu,
 * memory and disk from every other platform on the same machine.  Each
 * platform says which machine it is on when it registers, see "Builder
 * hardware" in the README, and here they are grouped by it.
 *
 * A group is made the first time a platform names its hardware, and lives
 * until the server stops.  The machine is known by that name everywhere, in
 * the logs and on the web next to each platform, so the ones that share a
 * machine can be seen to.
 *
 * Each group belongs to a basis, what the planner has learned about that
 * kind of machine, see sais_basis_t.  A machine is normally its own basis.
 * The VMs sai-virt spawns from one basis image are identical, with their own
 * cores and memory each, so each is its own machine for load but they share
 * a basis, found from the name sai-virt gives them, see
 * sais_hardware_basis_name().
 *
 * The group keeps the machine's load: the demand of every step in flight on any
 * of its platforms, where a step's demand is the SAI_PARALLEL it was given if
 * it scales with it, the cores it was seen using if it runs wide whatever it's
 * given, and 1 if it doesn't use it, see s-planner.c.  Alongside the load
 * runs its integral, demand x microseconds since the server started, so when a
 * step's row lands the mean load the machine carried while it ran is the
 * integral's rise over the step's run divided by the run.  That mean is what
 * the row is filed under, and the curve the planner reads is what the rows say
 * the machine delivered at each load.
 */

#include <libwebsockets.h>
#include <string.h>

#include "s-private.h"

sais_hardware_t *
sais_hardware_find(struct vhd *vhd, const char *name)
{
	if (!name || !name[0])
		return NULL;

	lws_start_foreach_dll(struct lws_dll2 *, p, vhd->hardware_owner.head) {
		sais_hardware_t *hw = lws_container_of(p, sais_hardware_t, list);

		if (!strcmp(hw->name, name))
			return hw;
	} lws_end_foreach_dll(p);

	return NULL;
}

/*
 * The basis a machine of this hardware name belongs to.  sai-virt names the
 * VMs it spawns from a basis image "sai-vm-<basis>-<n>", n being the slot,
 * see saiv_libvirt_name_is_ours() in v-libvirt.c, which this follows: the
 * basis of one of those is the name without the slot.  Anything else is its
 * own basis.  If sai-virt comes to say which basis a VM is from itself, this
 * is the one place that would change.
 */

void
sais_hardware_basis_name(const char *hardware, char *basis, size_t len)
{
	const char *dash = strrchr(hardware, '-'), *q;

	lws_strncpy(basis, hardware, len);

	if (strncmp(hardware, "sai-vm-", 7) || !dash ||
	    dash < hardware + 7 || !dash[1])
		return;

	for (q = dash + 1; *q >= '0' && *q <= '9'; q++)
		;
	if (*q || q - (dash + 1) > 5)
		return;

	if ((size_t)(dash - hardware) < len)
		basis[dash - hardware] = '\0';
}

static sais_basis_t *
sais_basis_find(struct vhd *vhd, const char *name)
{
	lws_start_foreach_dll(struct lws_dll2 *, p, vhd->basis_owner.head) {
		sais_basis_t *b = lws_container_of(p, sais_basis_t, list);

		if (!strcmp(b->name, name))
			return b;
	} lws_end_foreach_dll(p);

	return NULL;
}

/* the basis for a hardware name, made if it's the first machine of it */

static sais_basis_t *
sais_basis_attach(struct vhd *vhd, const char *hardware)
{
	sais_basis_t *b;
	char name[96];

	sais_hardware_basis_name(hardware, name, sizeof(name));

	b = sais_basis_find(vhd, name);
	if (b)
		return b;

	b = malloc(sizeof(*b));
	if (!b)
		return NULL;

	memset(b, 0, sizeof(*b));
	b->hurt_load = -1;
	lws_strncpy(b->name, name, sizeof(b->name));
	lws_dll2_add_tail(&b->list, &vhd->basis_owner);

	return b;
}

/*
 * A platform registered, or registered again: put it in the group for the
 * hardware it says it's on, making the group if it's the first we heard of
 * that machine.
 */

void
sais_hardware_attach(struct vhd *vhd, sai_plat_t *sp)
{
	sais_hardware_t *hw = sais_hardware_find(vhd, sp->hardware);

	if (!hw) {
		hw = malloc(sizeof(*hw));
		if (!hw)
			return;

		memset(hw, 0, sizeof(*hw));
		hw->vhd		= vhd;
		hw->load_since	= lws_now_usecs();
		lws_strncpy(hw->name, sp->hardware, sizeof(hw->name));
		hw->basis = sais_basis_attach(vhd, hw->name);
		if (!hw->basis) {
			free(hw);
			return;
		}
		lws_dll2_add_tail(&hw->list, &vhd->hardware_owner);

		if (strcmp(hw->basis->name, hw->name))
			lwsl_notice("%s: new hardware %s, of basis %s\n",
				    __func__, hw->name, hw->basis->name);
		else
			lwsl_notice("%s: new hardware %s\n", __func__,
				    hw->name);
	}

	if (sp->hw != hw)
		lwsl_notice("%s: %s is on hardware %s\n", __func__,
			    sp->name, hw->name);

	sp->hw = hw;

	sais_hardware_touch(vhd, hw);
}

/*
 * The demand in flight on the machine: every step offered or running on any
 * of its platforms that are connected.  Idle slices count, they take the
 * machine like anything else.
 */

static int
sais_hardware_demand(struct vhd *vhd, const sais_hardware_t *hw, int *idle)
{
	int n = 0;

	*idle = 0;

	lws_start_foreach_dll(struct lws_dll2 *, p,
			      vhd->server.builder_owner.head) {
		sai_plat_t *sp = lws_container_of(p, sai_plat_t, sai_plat_list);

		if (sp->hw != hw || !sp->online || !sp->wsi)
			continue;

		lws_start_foreach_dll(struct lws_dll2 *, q,
				      sp->inflight_owner.head) {
			sai_uuid_list_t *ul = lws_container_of(q,
						sai_uuid_list_t, list);

			n += ul->demand;
			if (ul->idle)
				*idle += ul->demand;
		} lws_end_foreach_dll(q);
	} lws_end_foreach_dll(p);

	return n;
}

/*
 * Bring the load integral up to now at the load we had, and give each step
 * on the machine its share of the machine for that long, then take the load
 * as it is now.  Called whenever the load may have changed, before the
 * change is made, so what ran until now is accounted at the shares it had;
 * calling it when nothing changed costs nothing but the sums.
 */

void
sais_hardware_touch(struct vhd *vhd, sais_hardware_t *hw)
{
	lws_usec_t now = lws_now_usecs();

	if (now > hw->load_since) {
		hw->load_integral += (uint64_t)hw->load *
				     (uint64_t)(now - hw->load_since);
		sais_plan_account(vhd, hw, now - hw->load_since);
	}
	hw->load_since	= now;
	hw->load	= sais_hardware_demand(vhd, hw, &hw->load_idle);
}

/* every platform on the machine looks for work again */

void
sais_hardware_kick(struct vhd *vhd, sais_hardware_t *hw)
{
	lws_start_foreach_dll(struct lws_dll2 *, p,
			      vhd->server.builder_owner.head) {
		sai_plat_t *sp = lws_container_of(p, sai_plat_t, sai_plat_list);

		if (sp->hw != hw || !sp->wsi)
			continue;

		lws_sul_schedule(sp->cx, 0, &sp->sul_find_jobs,
				 sais_plat_find_jobs_cb, 1);
	} lws_end_foreach_dll(p);
}

/*
 * A step was offered: it's part of the machine's load from now until its
 * row lands or its task ends.  The integral is snapshotted with the step
 * included, so its mean load counts itself, as the row's company did.
 */

void
sais_hardware_step_started(struct vhd *vhd, sai_plat_t *sp,
			   sai_uuid_list_t *ul, int step,
			   const sais_plan_t *plan)
{
	sais_hardware_t *hw = sp->hw;

	/* what ran until now had the shares it had */
	if (hw)
		sais_hardware_touch(vhd, hw);

	ul->demand		= plan->demand;
	ul->own			= plan->own > 0 ? plan->own : 1000;
	ul->work		= plan->work_us;
	ul->work_done		= 0;
	ul->step		= step;
	ul->step_started	= lws_now_usecs();
	ul->step_ended		= 0;
	ul->plan_wall		= plan->wall_us;

	if (!hw)
		return;

	sais_hardware_touch(vhd, hw);
	ul->load_at_start = hw->load_integral;
}

/*
 * The mean load the machine carried while the step ran, x100, or -1 if we
 * can't say, eg, the platform isn't on a known machine or the step didn't
 * run long enough to measure.
 */

int
sais_hardware_step_load(struct vhd *vhd, sai_plat_t *sp,
			const sai_uuid_list_t *ul)
{
	sais_hardware_t *hw = sp->hw;
	lws_usec_t dur;

	if (!hw || !ul->demand || !ul->step_started)
		return -1;

	sais_hardware_touch(vhd, hw);

	dur = hw->load_since - ul->step_started;
	if (dur < LWS_US_PER_SEC)
		return -1;

	return (int)(((hw->load_integral - ul->load_at_start) * 100) /
		     (uint64_t)dur);
}

/*
 * The step is over, with its row or without: its demand is off the machine,
 * and whatever was waiting for the load to drop can look again.
 */

void
sais_hardware_step_ended(struct vhd *vhd, sai_plat_t *sp, sai_uuid_list_t *ul)
{
	sais_hardware_t *hw = sp->hw;

	if (!ul->demand)
		return;

	/* what ran until now had the shares it had */
	if (hw)
		sais_hardware_touch(vhd, hw);

	ul->demand		= 0;
	ul->step_started	= 0;
	ul->step_ended		= lws_now_usecs();
	ul->plan_wall		= 0;
	ul->work		= 0;
	ul->work_done		= 0;

	if (!hw)
		return;

	sais_hardware_touch(vhd, hw);
	sais_hardware_kick(vhd, hw);
	sais_plan_schedule(vhd);
}

/* the platform is going away, eg, its builder disconnected */

void
sais_hardware_plat_gone(struct vhd *vhd, sai_plat_t *sp)
{
	sais_hardware_t *hw = sp->hw;

	if (!hw)
		return;

	/* what ran until now had the shares it had */
	sais_hardware_touch(vhd, hw);

	/* so the kick doesn't reach the platform being freed */
	sp->hw = NULL;

	/* whatever it was running is gone from the machine's load */
	sais_hardware_touch(vhd, hw);
	sais_hardware_kick(vhd, hw);
}

/* "rv2: load 6, 3.9 cores of work from 4.1 busy", for the web and the logs */

void
sais_hardware_describe(const sai_plat_t *sp, char *info, size_t info_len)
{
	const sais_hardware_t *hw = sp->hw;
	char idle[24], upto[24], cores[48], hurt[32], c1[16], c2[16];

	if (!hw) {
		info[0] = '\0';
		return;
	}

	if (!hw->basis->curve_loaded) {
		lws_snprintf(info, info_len, "%s: load %d", hw->name,
			     hw->load);
		return;
	}

	idle[0] = '\0';
	if (hw->load_idle)
		lws_snprintf(idle, sizeof(idle), " (%d idle)", hw->load_idle);

	upto[0] = '\0';
	if (hw->basis->ceiling)
		lws_snprintf(upto, sizeof(upto), " of up to %d", hw->basis->ceiling);

	if (hw->basis->cap_x1000)
		lws_snprintf(cores, sizeof(cores),
			     ", %s cores of work from %s busy",

			     sais_plan_fmt_cores(c1, sizeof(c1),
					sais_plan_delivered(hw->vhd, hw)),
			     sais_plan_fmt_cores(c2, sizeof(c2),
						 hw->basis->cap_x1000));
	else
		lws_strncpy(cores, " (nothing measured yet)", sizeof(cores));

	hurt[0] = '\0';
	if (hw->basis->hurt_load >= 0)
		lws_snprintf(hurt, sizeof(hurt), " (%s)", hw->basis->hurt);

	lws_snprintf(info, info_len, "%s: load %d%s%s%s%s", hw->name,
		     hw->load, idle, upto, cores, hurt);
}

/* what the platform's machine is doing for the planner, for the web */

void
sais_hardware_plat_state(const sai_plat_t *sp, int *state, char *info,
			 size_t info_len)
{
	const sais_hardware_t *hw = sp->hw;

	*state = SAIS_PLAN_STATE_FREE;
	info[0] = '\0';

	if (!hw || !hw->wait_task[0])
		return;

	/*
	 * A step on this machine is waiting for its load to drop: say so on
	 * every platform of the machine, since it's the machine that's full
	 */
	*state = SAIS_PLAN_STATE_WAITING;
	sais_hardware_describe(sp, info, info_len);
}

void
sais_hardware_destroy(struct vhd *vhd)
{
	lws_start_foreach_dll_safe(struct lws_dll2 *, p, p1,
				   vhd->hardware_owner.head) {
		sais_hardware_t *hw = lws_container_of(p, sais_hardware_t, list);

		lws_dll2_remove(&hw->list);
		free(hw);
	} lws_end_foreach_dll_safe(p, p1);

	lws_start_foreach_dll_safe(struct lws_dll2 *, p, p1,
				   vhd->basis_owner.head) {
		sais_basis_t *b = lws_container_of(p, sais_basis_t, list);

		lws_dll2_remove(&b->list);
		free(b);
	} lws_end_foreach_dll_safe(p, p1);
}
