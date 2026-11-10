/*
 * Sai common utils
 *
 * Copyright (C) 2025 Andy Green <andy@warmcat.com>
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
 */

#include <libwebsockets.h>

#include <assert.h>

#include "include/private.h"

#if defined(WIN32)
#define write _write
#endif

int
sai_uuid16_create(struct lws_context *context, char *dest33)
{
	uint8_t uuid[16];
	int n;

	if (lws_get_random(context, uuid, sizeof(uuid)) != sizeof(uuid))
		return -1;

	for (n = 0; n < 16; n++)
		lws_snprintf(dest33 + (n * 2), 3, "%02X", uuid[n]);

	return 0;
}

/*
 * The key build metrics are stored and looked up under: the builder instance
 * ("host.platform") the task ran on, the task's name and the repo.  The ref
 * isn't in it: the same task on another branch builds much the same, and
 * keying on the ref left every new branch with no history at all.  The
 * builder makes it when it reports a step's metrics, and the server when it
 * plans a step from them, so both must hash the same things.
 */

int
sai_metrics_hash(uint8_t *key, size_t key_len, const char *sp_name,
		 const char *taskname, const char *project_name)
{
	struct lws_genhash_ctx ctx;
	uint8_t hash[32];

	if (lws_genhash_init(&ctx, LWS_GENHASH_TYPE_SHA256)		 ||
	    lws_genhash_update(&ctx, sp_name,	   strlen(sp_name))	 ||
	    lws_genhash_update(&ctx, taskname,	   strlen(taskname))	 ||
	    lws_genhash_update(&ctx, project_name, strlen(project_name)) ||
	    lws_genhash_destroy(&ctx, hash))
		return 1;

	lws_hex_from_byte_array(hash, sizeof(hash), (char *)key, key_len);
	key[key_len - 1] = '\0';

	return 0;
}

/*
 * Steps 0 and 1 are sai's own git mirror and checkout, whose script names the
 * repo, ref and hash, so they get fixed names.  The rest hash their line of
 * the build, with the whitespace around it ignored: the step's own text is
 * what decides what it costs, not which line it is on.
 */

int
sai_step_hash(char *hex, size_t hex_len, int build_step, const char *script)
{
	struct lws_genhash_ctx ctx;
	uint8_t hash[32];
	size_t len;

	if (hex_len < 65)
		return 1;

	switch (build_step) {
	case 0:
		lws_strncpy(hex, "git-mirror", hex_len);
		return 0;
	case 1:
		lws_strncpy(hex, "git-checkout", hex_len);
		return 0;
	default:
		break;
	}

	if (!script)
		return 1;

	while (*script == ' ' || *script == '\t' || *script == '\r' ||
	       *script == '\n')
		script++;
	len = strlen(script);
	while (len && (script[len - 1] == ' ' || script[len - 1] == '\t' ||
		       script[len - 1] == '\r' || script[len - 1] == '\n'))
		len--;

	if (lws_genhash_init(&ctx, LWS_GENHASH_TYPE_SHA256) ||
	    lws_genhash_update(&ctx, script, len) ||
	    lws_genhash_destroy(&ctx, hash))
		return 1;

	lws_hex_from_byte_array(hash, sizeof(hash), hex, hex_len);
	hex[hex_len - 1] = '\0';

	return 0;
}

const char *
sai_get_ref(const char *fullref)
{
	if (!strncmp(fullref, "refs/heads/", 11))
		return fullref + 11;

	if (!strncmp(fullref, "refs/tags/", 10))
		return fullref + 10;

	return fullref;
}

/*
 * Core single-pattern check for sai_artifacts_pattern_safe() /
 * sai_artifacts_list_safe(): a pattern is unsafe if it is absolute, has a
 * windows drive / UNC / ADS shape or backslash separators, or contains a
 * ".." that is a whole path component (ie, could climb out of the build
 * instance dir the pattern is scanned under).
 */
static int
artifacts_pattern_n_safe(const char *p, size_t len)
{
	size_t n;

	if (!len)
		return 1;

	if (p[0] == '/' || p[0] == '\\')
		return 0;

	for (n = 0; n < len; n++) {
		if (p[n] == ':' || p[n] == '\\')
			return 0;

		if (n + 1 < len && p[n] == '.' && p[n + 1] == '.' &&
		    (n == 0 || p[n - 1] == '/') &&
		    (n + 2 == len || p[n + 2] == '/' || p[n + 2] == '*'))
			return 0;
	}

	return 1;
}

int
sai_artifacts_pattern_safe(const char *pat)
{
	if (!pat)
		return 1;

	return artifacts_pattern_n_safe(pat, strlen(pat));
}

int
sai_artifacts_list_safe(const char *list)
{
	const char *p = list;

	if (!p)
		return 1;

	while (1) {
		const char *e = strchr(p, ',');
		size_t len = e ? (size_t)(e - p) : strlen(p);

		if (!artifacts_pattern_n_safe(p, len))
			return 0;

		if (!e)
			break;
		p = e + 1;
	}

	return 1;
}

/*
 * An artifact's name, as the producing builder named it, becomes a file name
 * on the builder of a task that runs after it, which may be windows.  It has
 * to be one plain path component that's fine everywhere: no separators,
 * drive colons or anything else special, and not hidden, "." or "..".
 * Windows also drops a trailing '.', and won't make a file whose name before
 * any '.' is a device, eg, "nul.zip".
 */
int
sai_input_name_ok(const char *name)
{
	static const char * const dev[] = { "con", "prn", "aux", "nul" };
	const char *dot;
	size_t n = 0, stem;
	char lc[4];

	if (!name || !name[0] || name[0] == '.')
		return 0;

	while (name[n]) {
		char c = name[n];

		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || c == '-' || c == '_' ||
		      c == '.' || c == '+'))
			return 0;
		if (++n > 64)
			return 0;
	}

	if (name[n - 1] == '.')
		return 0;

	dot = strchr(name, '.');
	stem = dot ? lws_ptr_diff_size_t(dot, name) : n;
	if (stem != 3 && stem != 4)
		return 1;

	for (n = 0; n < 3; n++)
		lc[n] = (char)((name[n] >= 'A' && name[n] <= 'Z') ?
					name[n] + ('a' - 'A') : name[n]);
	lc[3] = '\0';

	if (stem == 3) {
		for (n = 0; n < LWS_ARRAY_SIZE(dev); n++)
			if (!strcmp(lc, dev[n]))
				return 0;

		return 1;
	}

	/* COM1 - COM9, LPT1 - LPT9 */
	return !((!strcmp(lc, "com") || !strcmp(lc, "lpt")) &&
		 name[3] >= '1' && name[3] <= '9');
}

/*
 * Returns nonzero if s contains any byte that is dangerous to interpolate into
 * a shell context: the shell metacharacters ` $ ; | & < > ( ) \ and the quote
 * characters, plus glob chars, any control byte (< 0x20) or DEL.  Used to gate
 * attacker-influenced strings (repo names, fetch URLs) that end up in shell
 * scripts or filesystem paths on the builder.
 */
int
sai_str_has_shell_metachars(const char *s)
{
	const char *p = s;

	if (!s)
		return 0;

	while (*p) {
		unsigned char c = (unsigned char)*p;
		if (c < 0x20 || c == 0x7f)
			return 1;
		switch (c) {
		case '`':
		case '$':
		case ';':
		case '|':
		case '&':
		case '<':
		case '>':
		case '(':
		case ')':
		case '\\':
		case '\'':
		case '"':
		case '*':
		case '?':
		case '[':
		case ']':
		case '!':
		case '~':
		case '\n':
		case '\r':
			return 1;
		default:
			break;
		}
		p++;
	}

	return 0;
}

/*
 * A git object hash (sha1 or sha256, full or abbreviated) is hex only.
 * Returns nonzero if s is a plausible hash: [0-9a-fA-F]{4,64}.
 */
int
sai_is_git_hash(const char *s)
{
	size_t n = 0;

	if (!s)
		return 0;

	while (s[n]) {
		char c = s[n];
		if (!((c >= '0' && c <= '9') ||
		      (c >= 'a' && c <= 'f') ||
		      (c >= 'A' && c <= 'F')))
			return 0;
		n++;
	}

	return n >= 4 && n <= 64;
}

/*
 * A git ref short-name (what we store after sai_get_ref strips refs/heads/
 * etc) may legitimately contain alphanumerics and / . _ - only.  Returns
 * nonzero if s is a safe refname; rejects shell metacharacters, traversal
 * segments, and overlong values.
 */
int
sai_is_safe_ref(const char *s)
{
	size_t n = 0;

	if (!s || !*s)
		return 0;

	while (s[n]) {
		char c = s[n];
		if (!((c >= '0' && c <= '9') ||
		      (c >= 'a' && c <= 'z') ||
		      (c >= 'A' && c <= 'Z') ||
		      c == '/' || c == '.' || c == '_' || c == '-'))
			return 0;
		n++;
	}

	/* reject traversal-style segments defensively */
	if (strstr(s, ".."))
		return 0;

	return n <= 128;
}

const char *
sai_task_describe(sai_task_t *task, char *buf, size_t len)
{
	lws_snprintf(buf, len, "[%s(step %d/%d)]",
		     task->uuid, task->build_step, task->build_step_count);

	return buf;
}

void
saicom_sysinfo_log(struct lws_context *cx)
{
#if defined(LWS_WITH_SYS_INFO)
	const lws_sysinfo_item_t *it = NULL;
	struct lws_sysinfo *si;
	char line[256];

	si = lws_sysinfo_create(cx);
	if (!si) {
		lwsl_warn("%s: unable to take the system snapshot\n", __func__);
		return;
	}

	while ((it = lws_sysinfo_next(si, it))) {
		lws_sysinfo_describe(it, line, sizeof(line));
		lwsl_notice("sysinfo: %s\n", line);
	}

	lws_sysinfo_destroy(&si);
#else
	(void)cx;
	lwsl_notice("sysinfo: lws built without LWS_WITH_SYS_INFO\n");
#endif
}

void
sai_dump_stderr(const uint8_t *buf, size_t w)
{
	if ((ssize_t)write(2, "\n", 1) != (ssize_t)1 ||
	    (ssize_t)write(2, buf, LWS_POSIX_LENGTH_CAST(w)) != (ssize_t)w ||
	    (ssize_t)write(2, "\n", 1) != (ssize_t)1)
		lwsl_err("%s: failed to log to stderr\n", __func__);
}


int
sai_ss_queue_frag_on_buflist_REQUIRES_LWS_PRE(struct lws_ss_handle *h,
					      struct lws_buflist **buflist,
					      void *buf, size_t len,
					      unsigned int ss_flags)
{
	unsigned int *pi = (unsigned int *)((const char *)buf - sizeof(int));

	*pi = ss_flags;

	if (lws_buflist_append_segment(buflist, (uint8_t *)buf - sizeof(int),
				       len + sizeof(int)) < 0)
		lwsl_ss_err(h, "failed to append"); /* still ask to drain */

	if (lws_ss_request_tx(h))
		lwsl_ss_err(h, "failed to request tx");

	return 0;
}

int
sai_ss_serialize_queue_helper(struct lws_ss_handle *h,
			      struct lws_buflist **buflist,
			      const lws_struct_map_t *map,
			      size_t map_len, void *root)
{
	lws_struct_json_serialize_result_t r = 0;
	uint8_t buf[1100 + LWS_PRE], fi = 1;
	lws_struct_serialize_t *js;

	js = lws_struct_json_serialize_create(map, map_len, 0, root);
	if (!js) {
		lwsl_ss_warn(h, "Failed to serialize state update");
		return 1;
	}

	do {
		size_t w;

		r = lws_struct_json_serialize(js, buf + LWS_PRE,
					      sizeof(buf) - LWS_PRE, &w);

		sai_ss_queue_frag_on_buflist_REQUIRES_LWS_PRE(h, buflist,
				   buf + LWS_PRE, w, (unsigned int)((fi ? LWSSS_FLAG_SOM : 0) |
				   (r == LSJS_RESULT_FINISH ? LWSSS_FLAG_EOM : 0)));
		fi = 0;
	} while (r == LSJS_RESULT_CONTINUE);

	lws_struct_json_serialize_destroy(&js);

	return 0;
}

/*
 * The tx helpers send what was queued with the message's SS flags saved as an
 * int at the start of its first fragment.  Check the flags they came to make
 * sense after the last frame we sent.
 */

static void
sai_ss_tx_check_flags(struct lws_ss_handle *ss, int fl, int *flags)
{
	if ((fl & LWSSS_FLAG_SOM) && (((*flags) & 3) == 2)) {
		lwsl_ss_err(ss, "TX: Illegal LWSSS_FLAG_SOM after previous frame without LWSSS_FLAG_EOM");
		assert(0);
	}
	if (!(fl & LWSSS_FLAG_SOM) && ((*flags) & 3) == 3) {
		lwsl_ss_err(ss, "TX: Missing LWSSS_FLAG_SOM after previous frame with LWSSS_FLAG_EOM");
		assert(0);
	}
	if (!(fl & LWSSS_FLAG_SOM) && !((*flags) & 2)) {
		lwsl_ss_err(ss, "TX: Missing LWSSS_FLAG_SOM on first frame");
		assert(0);
	}

	*flags = fl;
}

/*
 * The lws_struct serializer writes nothing into less than about 100 bytes of
 * room, so this is the least we give it per call
 */
#define SAI_JSON_BUF_STEP	1024

static int
sai_json_buf_reserve(sai_json_buf_t *jb, size_t needed)
{
	size_t room = jb->room ? jb->room : 4096;
	uint8_t *alloc;

	if (jb->len + needed + 1 <= jb->room)
		return 0;

	while (jb->len + needed + 1 > room)
		room *= 2;

	alloc = realloc(jb->json ? jb->json - LWS_PRE : NULL, LWS_PRE + room);
	if (!alloc)
		return 1;

	jb->json = alloc + LWS_PRE;
	jb->room = room;

	return 0;
}

int
sai_json_buf_append(sai_json_buf_t *jb, const void *p, size_t len)
{
	if (sai_json_buf_reserve(jb, len))
		return 1;

	memcpy(jb->json + jb->len, p, len);
	jb->len += len;
	jb->json[jb->len] = '\0';

	return 0;
}

int
sai_json_buf_serialize(sai_json_buf_t *jb, const lws_struct_map_t *map,
		       size_t map_len, void *root)
{
	lws_struct_json_serialize_result_t r;
	lws_struct_serialize_t *js;

	js = lws_struct_json_serialize_create(map, map_len, 0, root);
	if (!js)
		return 1;

	do {
		size_t w;

		if (sai_json_buf_reserve(jb, SAI_JSON_BUF_STEP)) {
			lws_struct_json_serialize_destroy(&js);
			return 1;
		}

		/* the room less the byte for our NUL */
		r = lws_struct_json_serialize(js, jb->json + jb->len,
					      jb->room - jb->len - 1, &w);
		jb->len += w;
	} while (r == LSJS_RESULT_CONTINUE);

	lws_struct_json_serialize_destroy(&js);
	jb->json[jb->len] = '\0';

	return r != LSJS_RESULT_FINISH;
}

void
sai_json_buf_free(sai_json_buf_t *jb)
{
	if (jb->json)
		free(jb->json - LWS_PRE);

	memset(jb, 0, sizeof(*jb));
}

lws_ss_state_return_t
sai_ss_tx_from_buflist_helper(struct lws_ss_handle *ss, struct lws_buflist **buflist,
			      uint8_t *buf, size_t *len, int *flags)
{
	int *pi = (int *)lws_buflist_get_frag_start_or_NULL(buflist), depi;
	char som, som1, eom, final = 1;
	size_t fsl, used;

	if (!*buflist)
		return LWSSSSRET_TX_DONT_SEND;

	depi = *pi;

	fsl = lws_buflist_next_segment_len(buflist, NULL);

	lws_buflist_fragment_use(buflist, NULL, 0, &som, &eom);
	if (som) {
		fsl -= sizeof(int);
		lws_buflist_fragment_use(buflist, buf, sizeof(int), &som1, &eom);
	}
	if (!(depi & LWSSS_FLAG_SOM))
		som = 0;

	if (*len > fsl)
		*len = fsl;

	used = (size_t)lws_buflist_fragment_use(buflist, (uint8_t *)buf, *len, &som1, &eom);
	if (!used)
		return LWSSSSRET_TX_DONT_SEND;

	if (used < fsl || !(depi & LWSSS_FLAG_EOM)) /* we saved SS flags at the start of the buf */
		final = 0;

	*len = used;
	sai_ss_tx_check_flags(ss, (som ? LWSSS_FLAG_SOM : 0) |
				  (final ? LWSSS_FLAG_EOM : 0), flags);

	/* If there are more to send, request another writable callback */
	if (*buflist && lws_ss_request_tx(ss))
		lwsl_ss_warn(ss, "tx request failed");

	return LWSSSSRET_OK;
}

/* the same, from a buflist2 */

lws_ss_state_return_t
sai_ss_tx_from_buflist2_helper(struct lws_ss_handle *ss,
			       struct lws_buflist2_owner *bl, uint8_t *buf,
			       size_t *len, int *flags)
{
	int *pi = (int *)lws_buflist2_get_frag_start_or_NULL(bl), depi;
	char som, som1, eom, final = 1;
	size_t fsl, used;

	if (!pi)
		return LWSSSSRET_TX_DONT_SEND;

	depi = *pi;

	fsl = lws_buflist2_next_segment_len(bl, NULL);

	lws_buflist2_fragment_use(bl, NULL, 0, &som, &eom);
	if (som) {
		fsl -= sizeof(int);
		lws_buflist2_fragment_use(bl, buf, sizeof(int), &som1, &eom);
	}
	if (!(depi & LWSSS_FLAG_SOM))
		som = 0;

	if (*len > fsl)
		*len = fsl;

	used = (size_t)lws_buflist2_fragment_use(bl, (uint8_t *)buf, *len,
						 &som1, &eom);
	if (!used)
		return LWSSSSRET_TX_DONT_SEND;

	if (used < fsl || !(depi & LWSSS_FLAG_EOM)) /* we saved SS flags at the start of the buf */
		final = 0;

	*len = used;
	sai_ss_tx_check_flags(ss, (som ? LWSSS_FLAG_SOM : 0) |
				  (final ? LWSSS_FLAG_EOM : 0), flags);

	/* If there are more to send, request another writable callback */
	if (lws_buflist2_total_len(bl) && lws_ss_request_tx(ss))
		lwsl_ss_warn(ss, "tx request failed");

	return LWSSSSRET_OK;
}

