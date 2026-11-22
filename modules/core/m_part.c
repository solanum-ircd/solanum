/*
 *  ircd-ratbox: A slightly useful ircd.
 *  m_part.c: Parts a user from a channel.
 *
 *  Copyright (C) 1990 Jarkko Oikarinen and University of Oulu, Co Center
 *  Copyright (C) 1996-2002 Hybrid Development Team
 *  Copyright (C) 2002-2005 ircd-ratbox development team
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307
 *  USA
 */

#include "stdinc.h"
#include "channel.h"
#include "client.h"
#include "hash.h"
#include "match.h"
#include "ircd.h"
#include "numeric.h"
#include "send.h"
#include "s_serv.h"
#include "msg.h"
#include "parse.h"
#include "modules.h"
#include "s_conf.h"
#include "packet.h"
#include "inline/stringops.h"
#include "hook.h"
#include "s_newconf.h"

static const char part_desc[] = "Provides the PART command to leave a channel";

static bool
part_reason_sendable(struct Client *source_p, struct Channel *chptr, struct membership *msptr)
{
	if (! can_send(chptr, source_p, msptr))
		return false;

	// Allow chanops to bypass anti_spam_exit_message_time for PART messages
	if (is_chanop(msptr))
		return true;

	return (source_p->localClient->firsttime + ConfigFileEntry.anti_spam_exit_message_time) < rb_current_time();
}

static bool
part_reason_approved(struct MsgBuf *msgbuf_p, struct Client *source_p, struct Channel *chptr, const char **reason)
{
	hook_data_privmsg_channel hdata = {

		.msgtype        = MESSAGE_TYPE_PART,
		.source_p       = source_p,
		.chptr          = chptr,
		.text           = *reason,
		.approved       = 0,
		.msgbuf         = msgbuf_p,
	};

	call_hook(h_privmsg_channel, &hdata);

	// The reason may have been changed by a hook
	*reason = hdata.text;

	return (hdata.approved == 0 && ! EmptyString(*reason));
}

static void
part_propagate(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p, struct Channel *chptr,
               struct membership *msptr, const char *reason)
{
	if (EmptyString(reason))
	{
		sendto_server_tags(client_p, chptr, CAP_TS6, NOCAPS, msgbuf_p->n_tags, msgbuf_p->tags,
		    ":%s PART %s", use_id(source_p), chptr->chname);

		sendto_channel_local_tags(source_p, ALL_MEMBERS, NULL, chptr, msgbuf_p->n_tags, msgbuf_p->tags,
		    ":%s!%s@%s PART %s", source_p->name, source_p->username, source_p->host, chptr->chname);
	}
	else
	{
		sendto_server_tags(client_p, chptr, CAP_TS6, NOCAPS, msgbuf_p->n_tags, msgbuf_p->tags,
		    ":%s PART %s :%s", use_id(source_p), chptr->chname, reason);

		sendto_channel_local_tags(source_p, ALL_MEMBERS, NULL, chptr, msgbuf_p->n_tags, msgbuf_p->tags,
		    ":%s!%s@%s PART %s :%s", source_p->name, source_p->username, source_p->host, chptr->chname,
		    reason);
	}

	remove_user_from_channel(msptr);
}

static void
m_part(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p, int parc, const char *parv[])
{
	char *targets = LOCAL_COPY(parv[1]);
	char reasonbuf[REASONLEN + 1];
	const char *reason = reasonbuf;
	char *p = NULL;

	// Finish the flood grace period
	if (MyClient(source_p) && ! IsFloodDone(source_p))
		flood_endgrace(source_p);

	// A reason is optional
	if (parc > 2)
		rb_strlcpy(reasonbuf, parv[2], sizeof reasonbuf);
	else
		reasonbuf[0] = '\0';

	// Multiple channels can be given in one command
	for (char *target = rb_strtok_r(targets, ",", &p); target != NULL; target = rb_strtok_r(NULL, ",", &p))
	{
		struct Channel *chptr;
		struct membership *msptr;

		if ((chptr = find_channel(target)) == NULL)
		{
			sendto_one_numeric(source_p, ERR_NOSUCHCHANNEL, form_str(ERR_NOSUCHCHANNEL), target);
			continue;
		}
		if ((msptr = find_channel_membership(chptr, source_p)) == NULL)
		{
			sendto_one_numeric(source_p, ERR_NOTONCHANNEL, form_str(ERR_NOTONCHANNEL), target);
			continue;
		}

		if (MyClient(source_p) && ! IsOperGeneral(source_p) && ! IsExemptSpambot(source_p))
			check_spambot_warning(source_p, NULL);

		/* - If there was no reason given, we don't need to check whether the client is
		 *   local or not.  Just propagate the PART onwards with no reason attached to it.
		 *
		 * - If the client is remote, we don't need to run any checks on the reason.
		 *   Just propagate the PART onwards with the original reason attached.
		 *
		 * - If the client cannot send a reason, for example if they are banned from or
		 *   quieted on the channel, propagate the PART onwards with the reason stripped.
		 *
		 * - If the privmsg_channel hook approved sending the reason, propagate the PART
		 *   onwards with the now-possibly-modified reason attached to it.
		 *
		 * - If the privmsg_channel hook did NOT permit sending the reason, it may have
		 *   killed the source user in the process.  If this is NOT the case, propagate
		 *   the PART onwards with the reason stripped.
		 *
		 * - If the privmsg_channel hook DID kill the source user, then a QUIT (not PART)
		 *   has already been propagated, and the source user has already been removed
		 *   from all of their channels.  We should stop processing further targets in
		 *   this case, not propagate a PART, and not attempt to remove the user from the
		 *   channel.
		 */
		if (EmptyString(reason))
		{
			// No reason given
			part_propagate(msgbuf_p, client_p, source_p, chptr, msptr, NULL);
			continue;
		}
		if (! MyClient(source_p))
		{
			// Reason given, remote client
			part_propagate(msgbuf_p, client_p, source_p, chptr, msptr, reason);
			continue;
		}
		if (! part_reason_sendable(source_p, chptr, msptr))
		{
			// Reason given, local client, cannot send
			part_propagate(msgbuf_p, client_p, source_p, chptr, msptr, NULL);
			continue;
		}
		if (part_reason_approved(msgbuf_p, source_p, chptr, &reason))
		{
			// Reason given, local client, can send, approved
			part_propagate(msgbuf_p, client_p, source_p, chptr, msptr, reason);
			continue;
		}
		if (! IsDead(source_p))
		{
			// Reason given, local client, can send, denied, was not killed
			part_propagate(msgbuf_p, client_p, source_p, chptr, msptr, NULL);
			continue;
		}

		// Reason given, local client, can send, denied, was killed -- stop now
		break;
	}
}

static struct Message part_msgtab = {
	"PART", 0, 0, 0, 0,
	{ mg_unreg, {m_part, 2}, {m_part, 2}, mg_ignore, mg_ignore, {m_part, 2} }
};

static mapi_clist_av1 part_clist[] = { &part_msgtab, NULL };

DECLARE_MODULE_AV2(part, NULL, NULL, part_clist, NULL, NULL, NULL, NULL, part_desc);
