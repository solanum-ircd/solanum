/*
 * Solanum: a slightly advanced ircd
 * m_batch.c: provides support for client-initiated and propagated BATCH commands
 *
 * Copyright (c) 2025 Ryan Schmidt <skizzerz@skizzerz.net>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#include "stdinc.h"
#include "client.h"
#include "hash.h"
#include "ircd.h"
#include "numeric.h"
#include "s_conf.h"
#include "s_serv.h"
#include "send.h"
#include "msg.h"
#include "parse.h"
#include "hook.h"
#include "modules.h"
#include "batch.h"
#include "response.h"

#define MAX_NESTING_DEPTH 10
#define HasBatchFlag(x, y) (((x)->flags & (y)) == (y))

static const char batch_desc[] =
	"Provides the BATCH command for client-initiated or propagated batches";

static struct ev_entry *timeout_ev;

static int batch_modinit(void);
static void batch_moddeinit(void);
static void process_batch_tag(void *);
static void handle_batch_line(void *);
static void handle_client_exit(void *);
static void m_queue(struct MsgBuf *msgbuf, struct Client *client_p, struct Client *source_p, int parc, const char *parv[]);
static void m_batch(struct MsgBuf *msgbuf, struct Client *client_p, struct Client *source_p, int parc, const char *parv[]);

static struct Message batch_msgtab = {
	"BATCH", 0, 0, 0, 0,
	{mg_unreg, {m_batch, 2}, {m_batch, 2}, {m_batch, 2}, mg_ignore, {m_batch, 2}}
};

mapi_clist_av1 batch_clist[] = { &batch_msgtab, NULL };

mapi_hfn_list_av1 batch_hfnlist[] = {
	{ "message_handler", handle_batch_line },
	{ "message_tag", process_batch_tag },
	{ "client_exit", handle_client_exit },
	{ NULL, NULL }
};

DECLARE_MODULE_AV2(batch, batch_modinit, batch_moddeinit, batch_clist, NULL, batch_hfnlist, NULL, NULL, batch_desc);

static struct
{
	const struct Client *incoming_client;
	const struct MsgBuf *incoming_message;
} saved_global_context;

/* Restore global contextual pointers with the opening BATCH message */
static void
restore_global_context(struct Client *client_p, struct Batch *batch)
{
	saved_global_context.incoming_client = incoming_client;
	saved_global_context.incoming_message = incoming_message;
	incoming_client = client_p;
	incoming_message = &batch->start->msg;
}

static void
reset_global_context(void)
{
	incoming_client = saved_global_context.incoming_client;
	incoming_message = saved_global_context.incoming_message;
}

static bool
valid_batch_tag(const char *tag)
{
	for (; *tag != '\0'; tag++)
	{
		if (!IsIdChar(*tag) && *tag != '-')
			return false;
	}

	return true;
}

static void
abort_nested_batches(struct Client *client_p, struct Client *source_p, struct Batch *batch, bool warn)
{
	rb_dlink_list free_list = {0};
	rb_dlink_node *ptr, *next_ptr;
	struct ResponseInfo *info;

	RB_DLINK_FOREACH_SAFE(ptr, next_ptr, client_p->localClient->pending_batches.head)
	{
		struct Batch *other = ptr->data;
		if (other->parent == batch)
			rb_dlinkMoveNode(ptr, &client_p->localClient->pending_batches, &free_list);
	}

	RB_DLINK_FOREACH_SAFE(ptr, next_ptr, free_list.head)
	{
		struct Batch *other = ptr->data;
		abort_nested_batches(client_p, source_p, other, warn);
		restore_global_context(client_p, other);
		info = resume_response_batch(other->response_info);
		if (IsClient(source_p) && warn)
			sendto_one(source_p, ":%s FAIL BATCH INCOMPLETE %s :Nested batch not finished before enclosing batch",
				me.name, other->tag);

		client_p->localClient->pending_batch_lines -= other->len + 1;
		batch_free(other, info);
		reset_global_context();
		rb_dlinkDestroy(ptr, &free_list);
	}
}

static void
batch_timeout(void *arg)
{
	/* non-NULL arg indicates this is being called during module reload so we need to "time out" all batches */
	rb_dlink_node *cptr, *ptr, *next_ptr;
	rb_dlink_list timeout_list = {0};
	struct Client *client;
	time_t now = rb_current_time();

	RB_DLINK_FOREACH(cptr, lclient_list.head)
	{
		client = cptr->data;
		RB_DLINK_FOREACH_SAFE(ptr, next_ptr, client->localClient->pending_batches.head)
		{
			struct Batch* batch = ptr->data;
			/* nested batches get cleaned up with their parent */
			if (batch->parent != NULL)
				continue;

			if (arg != NULL || batch->expires <= now)
				rb_dlinkMoveNode(ptr, &client->localClient->pending_batches, &timeout_list);
		}

		RB_DLINK_FOREACH_SAFE(ptr, next_ptr, timeout_list.head)
		{
			struct Batch* batch = ptr->data;
			abort_nested_batches(client, client, batch, false);
			restore_global_context(client, batch);
			struct ResponseInfo *info = resume_response_batch(batch->response_info);
			sendto_one(client, ":%s FAIL BATCH TIMEOUT %s :Batch timed out",
				me.name, batch->tag);
			client->localClient->pending_batch_lines -= batch->len + 1;
			batch_free(batch, info);
			reset_global_context();
			rb_dlinkDestroy(ptr, &timeout_list);
		}
	}

	if (arg != NULL)
	{
		/* get rid of server batches only on module reload */
		RB_DLINK_FOREACH(cptr, serv_list.head)
		{
			client = cptr->data;
			RB_DLINK_FOREACH_SAFE(ptr, next_ptr, client->localClient->pending_batches.head)
			{
				struct Batch *batch = ptr->data;
				/* nested batches get freed automatically when freeing their parent,
				 * so we only need to get rid of the pending_batches node for nested batches here */
				if (batch->parent != NULL)
					rb_dlinkMoveNode(ptr, &client->localClient->pending_batches, &timeout_list);
				else
					rb_dlinkDestroy(ptr, &client->localClient->pending_batches);
			}

			RB_DLINK_FOREACH_SAFE(ptr, next_ptr, timeout_list.head)
			{
				struct Batch *batch = ptr->data;
				batch_free(batch, outgoing_response_info);
				rb_dlinkDestroy(ptr, &timeout_list);
			}

			client->localClient->pending_batch_lines = 0;
		}
	}
}

static void
handle_client_exit(void *data_)
{
	hook_data_client_exit *data = data_;
	rb_dlink_node *ptr, *next_ptr;

	if (!MyConnect(data->target))
		return;

	RB_DLINK_FOREACH_SAFE(ptr, next_ptr, data->target->localClient->pending_batches.head)
	{
		batch_free(ptr->data, outgoing_response_info);
		rb_dlinkDestroy(ptr, &data->target->localClient->pending_batches);
	}

	/* probably unnecessary but makes me feel better */
	data->target->localClient->pending_batch_lines = 0;
}

static void
finish_batch(struct Client *client_p, struct Client *source_p, struct Batch *batch)
{
	const struct BatchHandler *handler = get_batch_handler(batch->type);
	rb_dlink_node *ptr, *next_ptr;
	struct ResponseInfo *info;

	abort_nested_batches(client_p, source_p, batch, true);
	client_p->localClient->pending_batch_lines -= batch->len + 1;
	restore_global_context(client_p, batch);

	if (batch->response_info == NULL && IsServer(client_p))
		info = outgoing_response_info;
	else
		info = resume_response_batch(batch->response_info);

	if (handler == NULL || handler->handlers[source_p->handler] == NULL)
	{
		/* getting here means that we originally accepted this batch type but no longer recognize it;
		 * e.g. the supporting module got unloaded between batch start and finish.
		 * There isn't a good solution here so just reject it and let the client send any fallbacks separately. */
		if (IsClient(source_p))
			sendto_one(source_p, ":%s FAIL BATCH UNKNOWN_TYPE %s %s :Unrecognized batch type",
				me.name, batch->tag, batch->type);

		batch_free(batch, info);
		reset_global_context();
		return;
	}

	handler->handlers[source_p->handler](client_p, source_p, batch, handler->userdata);

	/* handle child batches */
	if (!HasBatchFlag(handler, BATCH_FLAG_SKIP_CHILDREN))
	{
		RB_DLINK_FOREACH_SAFE(ptr, next_ptr, batch->children.head)
		{
			struct Batch *child = ptr->data;
			rb_dlinkDestroy(ptr, &batch->children);
			/* global context isn't a stack, so ensure we reset to base before recursing */
			resume_response_batch(info);
			reset_global_context();
			finish_batch(client_p, source_p, child);
			restore_global_context(client_p, batch);
			info = resume_response_batch(batch->response_info);
		}
	}

	/* send a labeled-response ACK if needed; we wipe the batch context below and free its memory
	 * so we can't rely on the parse_end hook */
	if (batch->response_info != NULL)
	{
		if (MyClient(batch->response_info->source_p))
		{
			if ((batch->response_info->flags & RESPONSE_FLAG_SENT) == 0)
				sendto_one(batch->response_info->source_p, ":%s ACK", me.name);
		}
		else
		{
			sendto_one(outgoing_response_info->source_p, ":%s ENCAP %s ACK",
				me.id, outgoing_response_info->source_p->servptr->name);
		}
	}

	batch_free(batch, info);
	reset_global_context();
}

static void
handle_batch_line(void *data_)
{
	hook_data *data = data_;
	struct MsgBuf *msgbuf = data->arg1;
	struct MessageEntry *ehandler = data->arg2;

	if (msgbuf_get_tag(msgbuf, "batch") != NULL && strcasecmp(msgbuf->cmd, "BATCH") != 0)
		ehandler->handler = m_queue;
}

static void
m_queue(struct MsgBuf *msgbuf, struct Client *client_p, struct Client *source_p, int parc, const char *parv[])
{
	rb_dlink_node *ptr;
	struct BatchMessage *msg;
	const char *tag = msgbuf_get_tag(msgbuf, "batch");

	if (EmptyString(tag))
		return;

	RB_DLINK_FOREACH(ptr, client_p->localClient->pending_batches.head)
	{
		struct Batch *batch = ptr->data;
		if (!strcmp(batch->tag, tag))
		{
			msg = allocate_batch_message(msgbuf);
			rb_dlinkAddTailAlloc(msg, &batch->messages);
			batch->len++;
			client_p->localClient->pending_batch_lines++;
			/* ignore labels on batched messages */
			struct ResponseInfo *info = suspend_response_batch();
			if (info != NULL && info->remote_response == 0)
				free_response_batch(info, NULL);
			return;
		}
	}
}

static struct Batch *
find_pending_batch(struct Client *client_p, const char *tag)
{
	rb_dlink_node *ptr;

	if (tag == NULL)
		return NULL;

	RB_DLINK_FOREACH(ptr, client_p->localClient->pending_batches.head)
	{
		struct Batch *batch = ptr->data;
		if (!strcmp(batch->tag, tag))
		{
			return batch;
		}
	}

	return NULL;
}

static void
m_batch(struct MsgBuf *msgbuf, struct Client *client_p, struct Client *source_p, int parc, const char *parv[])
{
	struct Batch *batch = NULL, *parent = NULL;
	bool adding = *parv[1] == '+';
	const char *reftag = parv[1] + 1;
	const char *batch_tag = msgbuf_get_tag(msgbuf, "batch");

	if (batch_tag != NULL)
		parent = find_pending_batch(client_p, batch_tag);

	if (EmptyString(parv[1]) || parc < (adding ? 3 : 2))
	{
		if (IsClient(source_p))
			sendto_one(source_p, form_str(ERR_NEEDMOREPARAMS), me.name, source_p->name, "BATCH");
		return;
	}

	if (adding && EmptyString(parv[2]))
	{
		if (IsClient(source_p))
			sendto_one(source_p, form_str(ERR_NEEDMOREPARAMS), me.name, source_p->name, "BATCH");
		return;
	}

	if ((!adding && *parv[1] != '-') || EmptyString(reftag) || !valid_batch_tag(reftag))
	{
		if (IsClient(source_p))
			sendto_one(source_p, ":%s FAIL BATCH INVALID_REFTAG %s :Invalid reference tag",
				me.name, parv[1]);
		return;
	}

	batch = find_pending_batch(client_p, reftag);

	if (adding)
	{
		if (batch != NULL)
		{
			if (IsClient(source_p))
				sendto_one(source_p, ":%s FAIL BATCH INVALID_REFTAG %s :Reference tag already exists",
					me.name, reftag);
			return;
		}

		const struct BatchHandler *handler = get_batch_handler(parv[2]);
		if (parent != NULL)
		{
			const struct BatchHandler *parent_handler = get_batch_handler(parent->type);
			if (parent_handler == NULL || parent_handler->handlers[source_p->handler] == NULL)
			{
				/* parent batch type got unregistered while we were in the middle of receiving this batch... */
				if (IsClient(source_p))
					sendto_one(source_p, ":%s FAIL BATCH UNKNOWN_TYPE %s %s :Unrecognized batch type",
						me.name, parent->tag, parent->type);
				return;
			}

			if (!HasBatchFlag(parent_handler, BATCH_FLAG_SKIP_CHILDREN)
				&& (handler == NULL || handler->handlers[source_p->handler] == NULL))
			{
				if (IsClient(source_p))
					sendto_one(source_p, ":%s FAIL BATCH UNKNOWN_TYPE %s %s :Unrecognized batch type",
						me.name, reftag, parv[2]);
				return;
			}

			bool allowed = HasBatchFlag(parent_handler, BATCH_FLAG_ALLOW_ALL);
			const char *error = NULL;
			if (!allowed && parent_handler->child_allowed != NULL)
				allowed = parent_handler->child_allowed(client_p, source_p, parent, msgbuf, parent_handler->userdata, &error);

			if (!allowed)
			{
				if (IsClient(source_p))
				{
					if (error != NULL)
						sendto_one(source_p, ":%s FAIL BATCH %s", me.name, error);
					else
						sendto_one(source_p, ":%s FAIL BATCH INVALID_NESTING %s %s %s :The parent batch type does not allow this type to be nested under it",
							me.name, reftag, parent->type, parv[2]);
				}
				return;
			}

			int depth = 1;
			for (struct Batch *pb = parent; pb != NULL; pb = pb->parent)
				depth++;

			if (depth > MAX_NESTING_DEPTH)
			{
				if (IsClient(source_p))
					sendto_one(source_p, ":%s FAIL BATCH NESTING_LIMIT_EXCEEDED %s %d :This batch cannot be nested due to exceeding the maximum number of nesting levels",
						me.name, reftag, MAX_NESTING_DEPTH);
				return;
			}
		}
		else if (handler == NULL || handler->handlers[source_p->handler] == NULL)
		{
			if (IsClient(source_p))
				sendto_one(source_p, ":%s FAIL BATCH UNKNOWN_TYPE %s %s :Unrecognized batch type",
					me.name, reftag, parv[2]);
			return;
		}

		batch = batch_init(msgbuf);
		batch->parent = parent;
		rb_dlinkAddAlloc(batch, &client_p->localClient->pending_batches);
		client_p->localClient->pending_batch_lines++;

		/* postpone any labeled-response to when the batch completes */
		batch->response_info = suspend_response_batch();
		/* if labeled-response context came from solanum.chat/response, that tag is expected to be
		 * on every line sent s2s associated with that response. As such, don't store it here
		 * to prevent a handful of use-after-free issues. */
		if (batch->response_info != NULL && IsServer(client_p))
			batch->response_info = NULL;
	}
	else
	{
		/* previously rejected batch id? */
		if (batch == NULL)
			return;

		rb_dlinkFindDestroy(batch, &client_p->localClient->pending_batches);

		if (batch->parent != NULL)
		{
			/* Finished a nested batch but the outer batch isn't complete yet, don't process just yet
			 * Instead, add this batch to the parent so it gets completed alongside the parent
			 */
			abort_nested_batches(client_p, source_p, batch, true);
			rb_dlinkAddTailAlloc(batch, &batch->parent->children);
			/* we deducted this earlier but the batch is still pending, so re-add the consumed lines */
			client_p->localClient->pending_batch_lines += batch->len + 1;
		}
		else
		{
			finish_batch(client_p, source_p, batch);
		}
	}
}

static void
process_batch_tag(void *data_)
{
	hook_data_message_tag *data = data_;

	if (!strcmp(data->key, "batch"))
	{
		if (IsServer(data->client) || !EmptyString(data->value))
		{
			data->approved = MESSAGE_TAG_ALLOW;
			data->capmask = CLICAP_BATCH;
		}
	}
}

static int
batch_modinit(void)
{
	timeout_ev = rb_event_addish("batch-timeout", &batch_timeout, NULL, 30);
	return 1;
}

static void
batch_moddeinit(void)
{
	batch_timeout((void *)1);
	rb_event_delete(timeout_ev);
}
