/*
 * Sai web - ./src/web/w-eventdisk.c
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
 * The disk an event uses, kept up to date in the browsers
 *
 * Everything that is the event's alone, its tasks with their logs and
 * artifacts, is in its own db, so the disk its files use is what deleting the
 * event would free, see sai_event_db_disk().  Each event in an overview comes
 * with it, as "disk".
 *
 * After that, it grows as logs and artifacts arrive.  sai-server tells us
 * whenever it writes a batch of a task's logs, and whenever a task or event
 * changes, which includes an artifact arriving: we note the event as one whose
 * size may have changed, and at most every SAIW_EVDISK_INTERVAL_US look at
 * the files of the ones noted and tell the browsers what they come to, if
 * it's not what we told them last.
 *
 * It can shrink after the last change too: while the db is open, what was
 * written may still be in its -wal, which goes when the last user closes it.
 * sai-server keeps it open for a while after it last used it, so we keep
 * looking at an event while its -wal or -shm are there.
 */

#include <libwebsockets.h>
#include <string.h>

#include "w-private.h"

/* the most often we tell the browsers about the events that grew */
#define SAIW_EVDISK_INTERVAL_US		(10 * LWS_US_PER_SEC)
/* how long a change waits for others to go with it, when it can go now */
#define SAIW_EVDISK_SETTLE_US		(LWS_US_PER_SEC)
/* we look at no more than this many events at once, the rest go unnoted */
#define SAIW_EVDISK_PENDING_MAX		256

typedef struct saiw_evdisk {
	lws_dll2_t		list;
	uint64_t		sent; /* the disk we last told, or ~0 */
	char			uuid[33];
} saiw_evdisk_t;

static void
saiw_event_disk_cb(lws_sorted_usec_list_t *sul)
{
	struct vhd *vhd = lws_container_of(sul, struct vhd, sul_evdisk);
	uint8_t buf[LWS_PRE + 128], *start = buf + LWS_PRE;
	uint64_t disk;
	int n, files;

	vhd->evdisk_last = lws_now_usecs();

	lws_start_foreach_dll_safe(struct lws_dll2 *, p, p1,
				   vhd->evdisk_owner.head) {
		saiw_evdisk_t *ed = lws_container_of(p, saiw_evdisk_t, list);

		disk = sai_event_db_disk(vhd->sqlite3_path_lhs, ed->uuid,
					 NULL, &files);

		if (disk != ed->sent && saiw_event_visible(vhd, ed->uuid)) {
			n = lws_snprintf((char *)start, sizeof(buf) - LWS_PRE,
				"{\"schema\":\"com.warmcat.sai.eventdisk\","
				"\"uuid\":\"%s\",\"disk\":%llu}", ed->uuid,
				(unsigned long long)disk);
			saiw_ws_broadcast_browsers_REQUIRES_LWS_PRE(vhd, start,
					(size_t)n, lws_write_ws_flags(
						LWS_WRITE_TEXT, 1, 1));
		}
		ed->sent = disk;

		/* still open somewhere, it may yet shrink */
		if (files > 1)
			continue;

		lws_dll2_remove(&ed->list);
		free(ed);
	} lws_end_foreach_dll_safe(p, p1);

	if (vhd->evdisk_owner.count)
		lws_sul_schedule(vhd->context, 0, &vhd->sul_evdisk,
				 saiw_event_disk_cb, SAIW_EVDISK_INTERVAL_US);
}

/*
 * uuid is an event's, or one of its tasks', from sai-server: what's written
 * in its event's db may have changed
 */

void
saiw_event_disk_changed(struct vhd *vhd, const char *uuid)
{
	lws_usec_t now = lws_now_usecs(), at;
	char ev[33];
	saiw_evdisk_t *ed;
	int n;

	if (!uuid || strlen(uuid) < 32)
		return;

	/* a task uuid starts with its event's uuid */
	sai_task_uuid_to_event_uuid(ev, uuid);

	/* it goes in JSON and a path, it must be what an event uuid is */
	for (n = 0; n < 32; n++)
		if (!((ev[n] >= '0' && ev[n] <= '9') ||
		      (ev[n] >= 'a' && ev[n] <= 'f') ||
		      (ev[n] >= 'A' && ev[n] <= 'F')))
			return;

	lws_start_foreach_dll(struct lws_dll2 *, p, vhd->evdisk_owner.head) {
		ed = lws_container_of(p, saiw_evdisk_t, list);

		if (!strcmp(ed->uuid, ev))
			return; /* we'll look at it already */
	} lws_end_foreach_dll(p);

	if (vhd->evdisk_owner.count >= SAIW_EVDISK_PENDING_MAX)
		return;

	ed = malloc(sizeof(*ed));
	if (!ed)
		return;
	memset(ed, 0, sizeof(*ed));
	ed->sent = ~(uint64_t)0; /* whatever it is, we tell it */
	lws_strncpy(ed->uuid, ev, sizeof(ed->uuid));
	lws_dll2_add_tail(&ed->list, &vhd->evdisk_owner);

	if (vhd->sul_evdisk.list.owner)
		return; /* a look is coming */

	at = vhd->evdisk_last + SAIW_EVDISK_INTERVAL_US;
	if (at < now + SAIW_EVDISK_SETTLE_US)
		at = now + SAIW_EVDISK_SETTLE_US;

	lws_sul_schedule(vhd->context, 0, &vhd->sul_evdisk, saiw_event_disk_cb,
			 at - now);
}

void
saiw_event_disk_destroy(struct vhd *vhd)
{
	lws_sul_cancel(&vhd->sul_evdisk);

	lws_start_foreach_dll_safe(struct lws_dll2 *, p, p1,
				   vhd->evdisk_owner.head) {
		saiw_evdisk_t *ed = lws_container_of(p, saiw_evdisk_t, list);

		lws_dll2_remove(&ed->list);
		free(ed);
	} lws_end_foreach_dll_safe(p, p1);
}
