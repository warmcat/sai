/*
 * Sai builder - ./src/builder/b-inputs.c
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
 * Inputs, builder side: a task whose .sai.json configuration runs "after"
 * another gets that task's artifacts, fetched directly from sai-server
 * before its first step, the same way artifacts are uploaded to it.  See
 * the protocol in private.h, and READMEs/README-sai-json.md.
 *
 * They go in the task's job dir, outside src/ so the checkout doesn't remove
 * them, as $SAI_INPUTS_DIR for its build steps.  They're fetched into a
 * temp dir and only renamed to that once they've all arrived, so a task
 * never sees a partial set.  The job dir lasts for all the steps, and for
 * another run of the task on the same builder, so we fetch at step 1 only,
 * fresh each run.
 *
 * If they can't be fetched, the task fails, saying why: it would only fail
 * later and less clearly without them.
 */

#include <libwebsockets.h>

#include "b-private.h"

#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#if !defined(WIN32)
#include <unistd.h>
#endif

/* the longest one fetch can take before we give up on it */
#define SAIB_INPUTS_SESSION_MAX_US	(30 * 60 * LWS_US_PER_SEC)
/* how many times we try to fetch them, and how long between */
#define SAIB_INPUTS_TRIES		3
#define SAIB_INPUTS_RETRY_US		(5 * LWS_US_PER_SEC)

#if defined(WIN32)
static const char csep = '\\';
#else
static const char csep = '/';
#endif

typedef struct saib_inputs_ss {
	struct lws_ss_handle	*ss;
	void			*opaque_data;

	struct sai_nspawn	*ns;		/* NULL once it's abandoned */

	struct lejp_ctx		ctx;
	lws_struct_args_t	a;

	char			path[700];	/* the file being written */
	char			why[160];	/* why it didn't work */

	uint64_t		left;		/* of the file being written */
	uint64_t		total;		/* of all of them */
	int			fd;
	int			count;

	char			sent_auth;
	char			sent_hello;
	char			done;		/* all of them arrived */
	char			fatal;		/* no point trying again */
} saib_inputs_ss_t;

static int
saib_inputs_start(struct sai_nspawn *ns);

/* where they're fetched to, and where the task finds them */

static void
saib_inputs_dirs(struct sai_nspawn *ns, char *tmp, size_t tmp_len,
		 char *dir, size_t dir_len)
{
	/* ns->inp is the job dir, ending in a separator */
	lws_snprintf(tmp, tmp_len, "%s.sai-inputs", ns->inp);
	lws_snprintf(dir, dir_len, "%sinputs", ns->inp);
}

static void
saib_inputs_rm_rf(const char *path)
{
	lws_dir(path, NULL, lws_dir_rm_rf_cb);
	rmdir(path);
}

/*
 * While a fetch is going on, it's how long we let it take; between fetches,
 * when to try again
 */

static void
saib_inputs_sul_cb(lws_sorted_usec_list_t *sul)
{
	struct sai_nspawn *ns = lws_container_of(sul, struct sai_nspawn,
						 sul_inputs);

	if (ns->inputs_ss) {
		saib_inputs_ss_t *is = lws_ss_to_user_object(ns->inputs_ss);

		/* if it's stuck, it'll only get stuck again */
		lws_strncpy(is->why, "it took too long", sizeof(is->why));
		is->fatal = 1;
		lws_ss_destroy(&ns->inputs_ss);

		return;
	}

	if (saib_inputs_start(ns)) {
		saib_task_logf(ns->spm, ns, NULL, "Unable to fetch the "
			       "artifacts of %s, failing the task",
			       ns->task->after_name);
		ns->inputs_wait = 0;
		saib_set_ns_state(ns, NSSTATE_FAILED);
	}
}

static lws_ss_state_return_t
saib_inputs_tx(void *userobj, lws_ss_tx_ordinal_t ord, uint8_t *buf,
	       size_t *len, int *flags)
{
	saib_inputs_ss_t *is = (saib_inputs_ss_t *)userobj;
	lws_struct_serialize_t *js;
	sai_pool_hello_t hello;
	size_t w;

	if (!is->ns || is->sent_hello)
		return LWSSSSRET_TX_DONT_SEND;

	*flags = LWSSS_FLAG_SOM | LWSSS_FLAG_EOM;

	if (!is->sent_auth) {
		/* it lands on sai-server's /builder, so the link auth first */
		*len = (size_t)lws_snprintf((char *)buf, *len,
			 "{\"schema\":\"" SAI_LINKAUTH_SCHEMA
			 "\",\"secret\":\"%s\"}",
			 builder.link_key ? builder.link_key : "");
		is->sent_auth = 1;

		return lws_ss_request_tx(is->ss);
	}

	/* our own task, the server knows whose artifacts we want */

	memset(&hello, 0, sizeof(hello));
	lws_strncpy(hello.task_uuid, is->ns->task->uuid,
		    sizeof(hello.task_uuid));
	lws_strncpy(hello.nonce, is->ns->task->art_up_nonce,
		    sizeof(hello.nonce));

	js = lws_struct_json_serialize_create(lsm_schema_inputs_hello,
			LWS_ARRAY_SIZE(lsm_schema_inputs_hello), 0, &hello);
	if (!js)
		return LWSSSSRET_DESTROY_ME;
	lws_struct_json_serialize(js, buf, *len, &w);
	lws_struct_json_serialize_destroy(&js);
	*len = w;
	is->sent_hello = 1;

	return LWSSSSRET_OK;
}

/* the file we were writing has all arrived */

static int
saib_inputs_file_done(saib_inputs_ss_t *is)
{
	close(is->fd);
	is->fd = -1;
	is->count++;

	return 0;
}

/* the server is telling us about the next file, or that it's finished */

static int
saib_inputs_header(saib_inputs_ss_t *is, const sai_input_t *in)
{
	char tmp[600], dir[600];

	if (in->end) {
		if (in->err[0]) {
			lws_snprintf(is->why, sizeof(is->why), "sai-server "
				     "says: %s", in->err);
			is->fatal = 1;
			return -1;
		}
		if (in->count != is->count) {
			lws_snprintf(is->why, sizeof(is->why), "sai-server "
				     "says it sent %d, but %d arrived",
				     in->count, is->count);
			return -1;
		}
		is->done = 1;

		return 0;
	}

	if (!sai_input_name_ok(in->name)) {
		lws_snprintf(is->why, sizeof(is->why), "an artifact has an "
			     "unusable name");
		is->fatal = 1;
		return -1;
	}

	saib_inputs_dirs(is->ns, tmp, sizeof(tmp), dir, sizeof(dir));
	lws_snprintf(is->path, sizeof(is->path), "%s%c%s", tmp, csep,
		     in->name);

	is->fd = open(is->path, O_CREAT | O_TRUNC | O_WRONLY
#if defined(WIN32)
			| _O_BINARY
#endif
			, 0644);
	if (is->fd < 0) {
		lws_snprintf(is->why, sizeof(is->why), "unable to create %s: "
			     "errno %d", is->path, errno);
		is->fatal = 1;
		return -1;
	}

	is->left = in->len;
	if (!is->left)
		return saib_inputs_file_done(is);

	return 0;
}

static lws_ss_state_return_t
saib_inputs_rx(void *userobj, const uint8_t *buf, size_t len, int flags)
{
	saib_inputs_ss_t *is = (saib_inputs_ss_t *)userobj;
	int m;

	if (!is->ns || is->done)
		return LWSSSSRET_DESTROY_ME;

	if (is->fd >= 0) {
		/* it's the content of the file we're writing */

		if (len > is->left) {
			lws_snprintf(is->why, sizeof(is->why), "sai-server "
				     "sent more of an artifact than it said");
			return LWSSSSRET_DESTROY_ME;
		}

		if (len && (size_t)write(is->fd, buf,
#if defined(WIN32)
					 (unsigned int)
#endif
					 len) != len) {
			lws_snprintf(is->why, sizeof(is->why), "unable to "
				     "write %s: errno %d", is->path, errno);
			is->fatal = 1;
			return LWSSSSRET_DESTROY_ME;
		}

		is->left -= len;
		is->total += len;
		if (!is->left)
			saib_inputs_file_done(is);

		return LWSSSSRET_OK;
	}

	/* it's JSON about the next one, or the end */

	if (flags & LWSSS_FLAG_SOM) {
		memset(&is->a, 0, sizeof(is->a));
		is->a.map_st[0]		= lsm_schema_input;
		is->a.map_entries_st[0]	= LWS_ARRAY_SIZE(lsm_schema_input);
		is->a.ac_block_size	= 512;

		lws_struct_json_init_parse(&is->ctx, NULL, &is->a);
	}

	m = lejp_parse(&is->ctx, (uint8_t *)buf, (int)len);
	if (m == LEJP_CONTINUE)
		return LWSSSSRET_OK;

	if (m < 0 || !is->a.dest) {
		lws_snprintf(is->why, sizeof(is->why), "sai-server sent "
			     "something we can't understand");
		lwsac_free(&is->a.ac);
		return LWSSSSRET_DESTROY_ME;
	}

	m = saib_inputs_header(is, (sai_input_t *)is->a.dest);
	lwsac_free(&is->a.ac);

	if (m || is->done)
		/* either way, we're finished with the connection */
		return LWSSSSRET_DESTROY_ME;

	return LWSSSSRET_OK;
}

/*
 * The connection is over: if they all arrived, put them where the task will
 * look and let its first step start.  Otherwise try again, or fail the task.
 */

static void
saib_inputs_ended(saib_inputs_ss_t *is)
{
	struct sai_nspawn *ns = is->ns;
	char tmp[600], dir[600];

	ns->inputs_ss = NULL;
	lws_sul_cancel(&ns->sul_inputs);

	saib_inputs_dirs(ns, tmp, sizeof(tmp), dir, sizeof(dir));

	if (is->done && rename(tmp, dir)) {
		lws_snprintf(is->why, sizeof(is->why), "unable to rename %s "
			     "to %s: errno %d", tmp, dir, errno);
		is->done = 0;
		is->fatal = 1;
	}

	if (is->done) {
		saib_task_logf(ns->spm, ns, NULL, "Fetched %d artifact%s of "
			       "%s, %llu bytes, into %s", is->count,
			       is->count == 1 ? "" : "s",
			       ns->task->after_name,
			       (unsigned long long)is->total, dir);
		ns->inputs_wait = 0;

		if (!saib_pool_defer_spawn(ns) && saib_spawn_script(ns)) {
			saib_task_logf(ns->spm, ns, NULL, "Builder %s could "
				       "not start step %d, failing the task",
				       ns->sp->name, ns->task->build_step + 1);
			saib_set_ns_state(ns, NSSTATE_FAILED);
		}

		return;
	}

	if (!is->why[0])
		lws_strncpy(is->why, "the connection to sai-server ended",
			    sizeof(is->why));

	if (!is->fatal && ++ns->inputs_tries < SAIB_INPUTS_TRIES) {
		saib_task_logf(ns->spm, ns, NULL, "Fetching the artifacts of "
			       "%s failed, %s, trying again",
			       ns->task->after_name, is->why);
		lws_sul_schedule(builder.context, 0, &ns->sul_inputs,
				 saib_inputs_sul_cb, SAIB_INPUTS_RETRY_US);
		return;
	}

	saib_task_logf(ns->spm, ns, NULL, "Unable to fetch the artifacts of "
		       "%s, %s, failing the task", ns->task->after_name,
		       is->why);
	ns->inputs_wait = 0;
	saib_set_ns_state(ns, NSSTATE_FAILED);
}

static lws_ss_state_return_t
saib_inputs_state(void *userobj, void *sh, lws_ss_constate_t state,
		  lws_ss_tx_ordinal_t ack)
{
	saib_inputs_ss_t *is = (saib_inputs_ss_t *)userobj;

	switch (state) {
	case LWSSSCS_CREATING:
		is->ns = (struct sai_nspawn *)is->opaque_data;
		is->fd = -1;
		break;

	case LWSSSCS_CONNECTED:
		return lws_ss_request_tx(is->ss);

	case LWSSSCS_DISCONNECTED:
	case LWSSSCS_ALL_RETRIES_FAILED:
		return LWSSSSRET_DESTROY_ME;

	case LWSSSCS_TIMEOUT:
		return LWSSSSRET_DESTROY_ME;

	case LWSSSCS_DESTROYING:
		if (is->fd >= 0) {
			close(is->fd);
			is->fd = -1;
		}
		lwsac_free(&is->a.ac);

		if (is->ns)
			saib_inputs_ended(is);
		break;

	default:
		break;
	}

	return LWSSSSRET_OK;
}

const lws_ss_info_t ssi_sai_inputs = {
	.handle_offset			= offsetof(saib_inputs_ss_t, ss),
	.opaque_user_data_offset	= offsetof(saib_inputs_ss_t, opaque_data),
	.rx				= saib_inputs_rx,
	.tx				= saib_inputs_tx,
	.state				= saib_inputs_state,
	.user_alloc			= sizeof(saib_inputs_ss_t),
	.streamtype			= "sai_inputs"
};

/* start a fetch, from nothing: -1 if it couldn't be started */

static int
saib_inputs_start(struct sai_nspawn *ns)
{
	char tmp[600], dir[600];

	if (!ns->spm || !ns->spm->url)
		return -1;

	saib_inputs_dirs(ns, tmp, sizeof(tmp), dir, sizeof(dir));
	saib_inputs_rm_rf(tmp);
	saib_inputs_rm_rf(dir);

	if (mkdir(tmp, 0755)) {
		saib_task_logf(ns->spm, ns, NULL, "Unable to create %s: "
			       "errno %d", tmp, errno);
		return -1;
	}

	if (lws_ss_create(builder.context, 0, &ssi_sai_inputs, ns,
			  &ns->inputs_ss, NULL, NULL)) {
		lwsl_err("%s: unable to create inputs stream\n", __func__);
		ns->inputs_ss = NULL;
		return -1;
	}

	if (lws_ss_set_metadata(ns->inputs_ss, "url", ns->spm->url,
				strlen(ns->spm->url)))
		lwsl_warn("%s: unable to set metadata\n", __func__);

	lws_sul_schedule(builder.context, 0, &ns->sul_inputs,
			 saib_inputs_sul_cb, SAIB_INPUTS_SESSION_MAX_US);

	if (lws_ss_client_connect(ns->inputs_ss))
		lwsl_warn("%s: connect failed\n", __func__);

	return 0;
}

/*
 * The step would like to start: if it's the first step of a task that runs
 * after another, it waits for that task's artifacts.  Returns 1 if the step
 * was deferred, and will be spawned when they've arrived, or the task
 * failed if they couldn't be fetched; -1 if the fetch couldn't be started.
 */

int
saib_inputs_defer_spawn(struct sai_nspawn *ns)
{
	if (!ns->task->after_uuid[0] || ns->task->build_step)
		return 0;

	saib_task_logf(ns->spm, ns, NULL, "Fetching the artifacts of %s, "
		       "which this runs after", ns->task->after_name);

	ns->inputs_tries = 0;
	if (saib_inputs_start(ns))
		return -1;
	ns->inputs_wait = 1;

	return 1;
}

/* stop any fetch going on, without saying anything about the task */

void
saib_inputs_detach(struct sai_nspawn *ns)
{
	lws_sul_cancel(&ns->sul_inputs);

	if (ns->inputs_ss) {
		saib_inputs_ss_t *is = lws_ss_to_user_object(ns->inputs_ss);

		/* its DESTROYING mustn't touch the ns */
		is->ns = NULL;
		lws_ss_destroy(&ns->inputs_ss);
	}

	ns->inputs_wait = 0;
}

/*
 * The nspawn is being stopped while it waits for its inputs: it never
 * started, so it has to be failed here.  Returns 1 if it was waiting.
 */

int
saib_inputs_abort(struct sai_nspawn *ns)
{
	if (!ns->inputs_wait)
		return 0;

	saib_inputs_detach(ns);
	saib_set_ns_state(ns, NSSTATE_FAILED);
	if (!ns->idle_yield)
		ns->retcode = SAISPRF_TERMINATED;

	return 1;
}

/* what the task is told about its inputs */

void
saib_inputs_env(struct sai_nspawn *ns, char *buf, size_t len)
{
	char tmp[600], dir[600];

	buf[0] = '\0';
	if (!ns->task->after_uuid[0])
		return;

	saib_inputs_dirs(ns, tmp, sizeof(tmp), dir, sizeof(dir));

	lws_snprintf(buf, len,
#if defined(WIN32)
		     "set SAI_INPUTS_DIR=%s\n",
#else
		     "export SAI_INPUTS_DIR=%s\n",
#endif
		     dir);
}
