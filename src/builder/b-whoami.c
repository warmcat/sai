/*
 * sai-builder - src/builder/b-whoami.c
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
 * A builder in a VM sai-virt spawned (-O / -E) is a clone of a basis image,
 * so its conf can't say which VM it is.  sai-virt can tell, from the address
 * our requests come from, so before we connect to anything else we ask it at
 * our sai-power url, and take the name it knows the VM by as our host name.
 * Our /stay and /auto-power-off requests only mean anything to sai-virt under
 * that name.
 *
 * Until it tells us, we hold the system state short of OPERATIONAL, so we
 * don't connect to any server or take any task.  If sai-virt doesn't know us,
 * eg, the basis VM was booted by hand to maintain it, we never start, we just
 * keep asking: otherwise we'd build real tasks into the basis image.
 */

#include <libwebsockets.h>
#include <string.h>

#include "b-private.h"

#define SAIB_WHOAMI_RETRY_MIN_US	(2 * LWS_US_PER_SEC)
#define SAIB_WHOAMI_RETRY_MAX_US	(60 * LWS_US_PER_SEC)

LWS_SS_USER_TYPEDEF
	char			url[256]; /* ss metadata points here, not copied */
	char			reply[96];
	size_t			len;
	char			replied;
} saib_whoami_t;

/* sai-virt gets this long to say what our token is, or we go on without */
#define SAIB_VMTOKEN_WAIT_US		(10 * LWS_US_PER_SEC)

LWS_SS_USER_TYPEDEF
	char			url[256]; /* ss metadata points here, not copied */
	char			reply[SAI_VM_TOKEN_LEN + 32];
	size_t			len;
} saib_vmtoken_t;

static struct lws_ss_handle *ss_whoami, *ss_vmtoken;
static lws_sorted_usec_list_t sul_whoami, sul_vmtoken;
static lws_usec_t whoami_retry_us = SAIB_WHOAMI_RETRY_MIN_US;
static char whoami_done, whoami_named;

static void
sul_whoami_cb(lws_sorted_usec_list_t *sul);

/*
 * sai-virt names its VMs "sai-vm-<platform>-<n>", but anything we take as
 * our host name ends up in urls and logs, so be strict about what we accept
 */

static int
saib_whoami_name_ok(const char *p, size_t len)
{
	size_t n;

	if (!len || len > 64)
		return 0;

	for (n = 0; n < len; n++)
		if (!((p[n] >= 'a' && p[n] <= 'z') ||
		      (p[n] >= 'A' && p[n] <= 'Z') ||
		      (p[n] >= '0' && p[n] <= '9') ||
		      p[n] == '-' || p[n] == '_' || p[n] == '.'))
			return 0;

	return 1;
}

/*
 * Now we know which VM we are, we ask sai-virt for the token that proves to
 * sai-server we're this instance of it, at /token/<vm>.  sai-server holds a
 * builder that came in on a VM's token to that VM's name, and to tasks from
 * one event, see src/server/s-vm.c: nothing we run later can talk it out of
 * that, since the token is all it can show.  This is before we connect to
 * anything else or run anything from outside.
 *
 * A sai-virt from before tokens doesn't have one for us, and then we carry on
 * with the fleet's link-key from our conf, if the image has it, as before.
 * Either way we finish here, and go on to OPERATIONAL from sul_whoami_cb().
 */

static void
saib_vmtoken_finish(const char *why)
{
	if (whoami_done)
		return;

	if (builder.vm_token[0])
		lwsl_notice("%s: sai-virt gave us our VM's token\n", __func__);
	else
		lwsl_notice("%s: no VM token (%s): using the conf's link-key\n",
			    __func__, why);

	lws_sul_cancel(&sul_vmtoken);
	whoami_done = 1;

	/* move on from outside any ss callback */
	lws_sul_schedule(builder.context, 0, &sul_whoami, sul_whoami_cb, 1);
}

static void
sul_vmtoken_cb(lws_sorted_usec_list_t *sul)
{
	saib_vmtoken_finish("sai-virt didn't answer");
}

static lws_ss_state_return_t
saib_vmtoken_rx(void *userobj, const uint8_t *buf, size_t len, int flags)
{
	saib_vmtoken_t *g = (saib_vmtoken_t *)userobj;
	size_t n;

	if (flags & LWSSS_FLAG_SOM)
		g->len = 0;

	n = sizeof(g->reply) - 1 - g->len;
	if (len < n)
		n = len;
	memcpy(g->reply + g->len, buf, n);
	g->len += n;

	if (!(flags & LWSSS_FLAG_EOM))
		return LWSSSSRET_OK;

	g->reply[g->len] = '\0';
	while (g->len && (g->reply[g->len - 1] == '\n' ||
			  g->reply[g->len - 1] == '\r'))
		g->reply[--g->len] = '\0';

	if (g->len == 5 + SAI_VM_TOKEN_LEN && !memcmp(g->reply, "ACK: ", 5)) {
		for (n = 5; n < g->len; n++)
			if (!((g->reply[n] >= '0' && g->reply[n] <= '9') ||
			      (g->reply[n] >= 'a' && g->reply[n] <= 'f')))
				break;
		if (n == g->len)
			lws_strncpy(builder.vm_token, g->reply + 5,
				    sizeof(builder.vm_token));
	}

	saib_vmtoken_finish("sai-virt has none for us");

	return LWSSSSRET_OK;
}

static lws_ss_state_return_t
saib_vmtoken_tx(void *userobj, lws_ss_tx_ordinal_t ord, uint8_t *buf,
		size_t *len, int *flags)
{
	*len = 0;
	*flags = LWSSS_FLAG_SOM | LWSSS_FLAG_EOM;

	return LWSSSSRET_OK;
}

static lws_ss_state_return_t
saib_vmtoken_state(void *userobj, void *sh, lws_ss_constate_t state,
		   lws_ss_tx_ordinal_t ack)
{
	switch (state) {
	case LWSSSCS_DISCONNECTED:
	case LWSSSCS_ALL_RETRIES_FAILED:
		/* it answered, or it has no such thing to ask for */
		saib_vmtoken_finish("sai-virt has none for us");
		break;

	default:
		break;
	}

	return LWSSSSRET_OK;
}

LWS_SS_INFO("sai_power", saib_vmtoken_t)
	.rx				= saib_vmtoken_rx,
	.tx				= saib_vmtoken_tx,
	.state				= saib_vmtoken_state,
};

static void
saib_vmtoken_start(void)
{
	saib_vmtoken_t *g;

	if (lws_ss_create(builder.context, 0, &ssi_saib_vmtoken_t, NULL,
			  &ss_vmtoken, NULL, NULL)) {
		saib_vmtoken_finish("unable to create the stream to ask");
		return;
	}

	g = (saib_vmtoken_t *)lws_ss_to_user_object(ss_vmtoken);
	lws_snprintf(g->url, sizeof(g->url), "%s/token/%s",
		     builder.url_sai_power, builder.host);
	if (lws_ss_set_metadata(ss_vmtoken, "url", g->url, strlen(g->url)))
		lwsl_err("%s: unable to set url\n", __func__);

	lws_sul_schedule(builder.context, 0, &sul_vmtoken, sul_vmtoken_cb,
			 SAIB_VMTOKEN_WAIT_US);

	if (lws_ss_client_connect(ss_vmtoken))
		lwsl_ss_err(ss_vmtoken, "unable to connect");

	if (lws_ss_request_tx(ss_vmtoken))
		lwsl_ss_warn(ss_vmtoken, "unable to request tx");
}

static void
saib_whoami_reply(saib_whoami_t *g)
{
	char *host;
	size_t n;

	if (g->len < 5 || memcmp(g->reply, "ACK: ", 5)) {
		lwsl_warn("%s: sai-virt at %s doesn't know this VM: '%.*s', "
			  "asking again in %ds\n", __func__, g->url,
			  (int)g->len, g->reply,
			  (int)(whoami_retry_us / LWS_US_PER_SEC));
		return;
	}

	n = g->len - 5;
	while (n && (g->reply[5 + n - 1] == '\n' ||
		     g->reply[5 + n - 1] == '\r'))
		n--;

	if (!saib_whoami_name_ok(g->reply + 5, n)) {
		lwsl_err("%s: unusable name from sai-virt: '%.*s'\n", __func__,
			 (int)g->len, g->reply);
		return;
	}

	host = lwsac_use(&builder.conf_head, n + 1, 512);
	if (!host)
		return;

	memcpy(host, g->reply + 5, n);
	host[n] = '\0';

	lwsl_notice("%s: sai-virt knows this VM as %s (conf had %s)\n",
		    __func__, host, builder.host ? builder.host : "none");

	builder.host = host;
	whoami_named = 1;

	/* and what proves it, before we go on: see saib_vmtoken_finish() */
	if (!ss_vmtoken)
		saib_vmtoken_start();
}

static lws_ss_state_return_t
saib_whoami_rx(void *userobj, const uint8_t *buf, size_t len, int flags)
{
	saib_whoami_t *g = (saib_whoami_t *)userobj;
	size_t n;

	if (flags & LWSSS_FLAG_SOM)
		g->len = 0;

	n = sizeof(g->reply) - g->len;
	if (len < n)
		n = len;
	memcpy(g->reply + g->len, buf, n);
	g->len += n;

	if (flags & LWSSS_FLAG_EOM) {
		g->replied = 1;
		saib_whoami_reply(g);
	}

	return LWSSSSRET_OK;
}

static lws_ss_state_return_t
saib_whoami_tx(void *userobj, lws_ss_tx_ordinal_t ord, uint8_t *buf,
	       size_t *len, int *flags)
{
	*len = 0;
	*flags = LWSSS_FLAG_SOM | LWSSS_FLAG_EOM;

	return LWSSSSRET_OK;
}

static lws_ss_state_return_t
saib_whoami_state(void *userobj, void *sh, lws_ss_constate_t state,
		  lws_ss_tx_ordinal_t ack)
{
	saib_whoami_t *g = (saib_whoami_t *)userobj;

	switch (state) {
	case LWSSSCS_CONNECTING:
		g->replied = 0;
		break;

	case LWSSSCS_DISCONNECTED:
		/*
		 * Failing to connect is retried by the stream's own policy:
		 * we only have to ask again if sai-virt answered, but didn't
		 * know us
		 */
		if (!g->replied)
			break;
		/* fallthru */
	case LWSSSCS_ALL_RETRIES_FAILED:
		/* once it has named us, what's left is the token's business */
		if (!whoami_done && !whoami_named)
			lws_sul_schedule(builder.context, 0, &sul_whoami,
					 sul_whoami_cb, whoami_retry_us);
		break;

	default:
		break;
	}

	return LWSSSSRET_OK;
}

LWS_SS_INFO("sai_power", saib_whoami_t)
	.rx				= saib_whoami_rx,
	.tx				= saib_whoami_tx,
	.state				= saib_whoami_state,
};

static void
sul_whoami_cb(lws_sorted_usec_list_t *sul)
{
	if (whoami_done || !ss_whoami) {
		/*
		 * Either we know who we are, or we couldn't create the stream
		 * yet, and going through the transition again retries that
		 */
		lws_ss_destroy(&ss_whoami);
		if (ss_vmtoken)
			lws_ss_destroy(&ss_vmtoken);
		lws_state_transition_steps(
			lws_system_get_state_manager(builder.context),
			LWS_SYSTATE_OPERATIONAL);
		return;
	}

	if (lws_ss_client_connect(ss_whoami))
		lwsl_ss_err(ss_whoami, "unable to connect");

	if (lws_ss_request_tx(ss_whoami))
		lwsl_ss_warn(ss_whoami, "unable to request tx");

	whoami_retry_us *= 2;
	if (whoami_retry_us > SAIB_WHOAMI_RETRY_MAX_US)
		whoami_retry_us = SAIB_WHOAMI_RETRY_MAX_US;
}

/*
 * Called from the system state notifier as we try to go OPERATIONAL: returns
 * nonzero while we have to hold off, having started asking if we weren't
 * already.
 */

int
saib_whoami_pending(void)
{
	saib_whoami_t *g;

	if (!saib_is_ephemeral() || whoami_done)
		return 0;

	if (ss_whoami)
		return 1; /* still asking */

	if (!builder.url_sai_power) {
		lwsl_err("%s: in a sai-virt VM, but no sai-power url in conf "
			 "to ask sai-virt which VM we are: carrying on as %s, "
			 "sai-virt won't recognize us\n", __func__,
			 builder.host ? builder.host : "unknown");
		whoami_done = 1;

		return 0;
	}

	if (lws_ss_create(builder.context, 0, &ssi_saib_whoami_t, NULL,
			  &ss_whoami, NULL, NULL)) {
		lwsl_err("%s: unable to create whoami stream\n", __func__);
		lws_sul_schedule(builder.context, 0, &sul_whoami,
				 sul_whoami_cb, SAIB_WHOAMI_RETRY_MIN_US);

		return 1;
	}

	g = (saib_whoami_t *)lws_ss_to_user_object(ss_whoami);
	lws_snprintf(g->url, sizeof(g->url), "%s/whoami", builder.url_sai_power);
	if (lws_ss_set_metadata(ss_whoami, "url", g->url, strlen(g->url)))
		lwsl_err("%s: unable to set url\n", __func__);

	/*
	 * We don't tell it anything: it knows which VM we are from the
	 * address our request comes from, and says so if it doesn't
	 */
	lwsl_notice("%s: asking sai-virt which VM we are, from the address "
		    "we reach it from: %s\n", __func__, g->url);

	lws_sul_schedule(builder.context, 0, &sul_whoami, sul_whoami_cb, 1);

	return 1;
}
