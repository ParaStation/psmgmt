/*
 * ParaStation
 *
 * Copyright (C) 2017-2021 ParTec Cluster Competence Center GmbH, Munich
 * Copyright (C) 2021-2026 ParTec AG, Munich
 *
 * This file may be distributed under the terms of the Q Public License
 * as defined in the file LICENSE.QPL included in the packaging of this
 * file.
 */
#include "psslurmmsg.h"

#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "pscio.h"
#include "pluginconfig.h"
#include "pluginmalloc.h"
#include "selector.h"
#include "timer.h"

#include "slurmcommon.h"
#include "slurmmsg.h"
#include "psslurmcomm.h"
#include "psslurmconfig.h"
#include "psslurmlog.h"
#include "psslurmpack.h"
#include "psslurmproto.h"
#include "psslurmprototypes.h"

/* list which holds all buffered messages */
static LIST_HEAD(msgBufList);

#define typeentry(typename) case typename: return #typename

const char *msgType2String(int type)
{
    switch(type) {
	typeentry(REQUEST_BATCH_JOB_LAUNCH);
	typeentry(REQUEST_LAUNCH_TASKS);
	typeentry(REQUEST_SIGNAL_TASKS);
	typeentry(REQUEST_TERMINATE_TASKS);
	typeentry(REQUEST_KILL_PREEMPTED);
	typeentry(REQUEST_KILL_TIMELIMIT);
	typeentry(REQUEST_REATTACH_TASKS);
	typeentry(REQUEST_SUSPEND_INT);
	typeentry(REQUEST_ABORT_JOB);
	typeentry(REQUEST_TERMINATE_JOB);
	typeentry(REQUEST_COMPLETE_BATCH_SCRIPT);
	typeentry(REQUEST_UPDATE_JOB_TIME);
	typeentry(REQUEST_SHUTDOWN);
	typeentry(REQUEST_RECONFIGURE);
	typeentry(REQUEST_REBOOT_NODES);
	typeentry(REQUEST_NODE_REGISTRATION_STATUS);
	typeentry(REQUEST_PING);
	typeentry(REQUEST_HEALTH_CHECK);
	typeentry(REQUEST_ACCT_GATHER_UPDATE);
	typeentry(REQUEST_ACCT_GATHER_ENERGY);
	typeentry(REQUEST_JOB_ID);
	typeentry(REQUEST_FILE_BCAST);
	typeentry(REQUEST_STEP_COMPLETE);
	typeentry(REQUEST_JOB_STEP_STAT);
	typeentry(REQUEST_JOB_STEP_PIDS);
	typeentry(REQUEST_DAEMON_STATUS);
	typeentry(REQUEST_JOB_NOTIFY);
	typeentry(REQUEST_FORWARD_DATA);
	typeentry(REQUEST_LAUNCH_PROLOG);
	typeentry(REQUEST_COMPLETE_PROLOG);
	typeentry(RESPONSE_PING_SLURMD);
	typeentry(RESPONSE_SLURM_RC);
	typeentry(RESPONSE_ACCT_GATHER_UPDATE);
	typeentry(RESPONSE_ACCT_GATHER_ENERGY);
	typeentry(RESPONSE_JOB_ID);
	typeentry(RESPONSE_JOB_STEP_STAT);
	typeentry(RESPONSE_JOB_STEP_PIDS);
	typeentry(RESPONSE_LAUNCH_TASKS);
	typeentry(RESPONSE_FORWARD_FAILED);
	typeentry(MESSAGE_TASK_EXIT);
	typeentry(MESSAGE_NODE_REGISTRATION_STATUS);
	typeentry(MESSAGE_EPILOG_COMPLETE);
	typeentry(RESPONSE_REATTACH_TASKS);
	typeentry(REQUEST_STEP_COMPLETE_AGGR);
	typeentry(REQUEST_NETWORK_CALLERID);
	typeentry(MESSAGE_COMPOSITE);
	typeentry(RESPONSE_MESSAGE_COMPOSITE);
	typeentry(RESPONSE_NODE_REGISTRATION);
	typeentry(REQUEST_CONFIG);
	typeentry(RESPONSE_CONFIG);
	typeentry(REQUEST_JOB_STEP_CREATE);
	typeentry(RESPONSE_JOB_STEP_CREATE);
	typeentry(SRUN_JOB_COMPLETE);
	typeentry(REQUEST_CANCEL_JOB_STEP);
	typeentry(SRUN_NODE_FAIL);
	typeentry(SRUN_TIMEOUT);
	typeentry(REQUEST_UPDATE_JOB_STEP);
	typeentry(REQUEST_STEP_LAYOUT);
	typeentry(REQUEST_JOB_SBCAST_CRED);
	typeentry(REQUEST_HET_JOB_ALLOC_INFO);
	typeentry(REQUEST_NODE_HEALTH_CHECK);
	typeentry(REQUEST_RUN_POWER_ACTION);
	typeentry(REQUEST_JOB_MEM_USAGE);
	typeentry(RESPONSE_JOB_MEM_USAGE);
	typeentry(REQUEST_UPDATE_JOB_MEM);
	typeentry(RESPONSE_UPDATE_JOB_MEM);
	typeentry(REQUEST_STEPMGR_RESIZE_KILL_STEPS);
	typeentry(REQUEST_AUTH_TOKEN);
	typeentry(RESPONSE_AUTH_TOKEN);
	typeentry(REQUEST_KILL_JOBS);
	typeentry(RESPONSE_KILL_JOBS);
	typeentry(REQUEST_STEPS_DRAINED_SUBSCRIBE);
	typeentry(SRUN_PING);
	typeentry(SRUN_USER_MSG);
	typeentry(SRUN_EXEC);
	typeentry(SRUN_STEP_MISSING);
	typeentry(SRUN_REQUEST_SUSPEND);
	typeentry(SRUN_STEP_SIGNAL);
	typeentry(SRUN_NET_FORWARD);
	typeentry(SRUN_STEPS_DRAINED);
    }

    static char buf[64];
    snprintf(buf, sizeof(buf), "<unkown %d>", type);

    return buf;
}

const char *strRemoteAddr(Slurm_Msg_t *sMsg)
{
    static char addr[64];
    snprintf(addr, sizeof(addr), "%u.%u.%u.%u:%u",
	     (sMsg->head.addr.ip & 0x000000ff),
	     (sMsg->head.addr.ip & 0x0000ff00) >> 8,
	     (sMsg->head.addr.ip & 0x00ff0000) >> 16,
	     (sMsg->head.addr.ip & 0xff000000) >> 24,
	     sMsg->head.addr.port);
    return addr;
}

void initSlurmMsg(Slurm_Msg_t *sMsg)
{
    memset(sMsg, 0, sizeof(*sMsg));
    sMsg->sock = -1;
    sMsg->source = -1;
    initSlurmMsgHead(&sMsg->head);
}

void clearSlurmMsg(Slurm_Msg_t *sMsg)
{
    if (sMsg->unpData) freeUnpackMsgData(sMsg);
    freeSlurmMsgHead(&sMsg->head);

    initSlurmMsg(sMsg);
}

void dupSlurmMsgHead(Slurm_Msg_Header_t *dupHead, Slurm_Msg_Header_t *head)
{
    if (!dupHead || !head) {
	flog("invalid dupHead or head\n");
	return;
    }

    memcpy(dupHead, head, sizeof(*dupHead));

    if (head->fwNodeList) dupHead->fwNodeList = ustrdup(head->fwNodeList);
    if (head->fwAliasNetCred) dupHead->fwAliasNetCred = ustrdup(head->fwAliasNetCred);
    if (head->fwResSize) {
	dupHead->fwRes = umalloc(head->fwResSize * sizeof(*dupHead->fwRes));

	memcpy(dupHead->fwRes, head->fwRes,
	       head->fwResSize * sizeof(Slurm_Forward_Res_t));

	for (uint16_t i = 0; i < head->fwResSize; i++) {
	    dupHead->fwRes[i].body = PSdbDup(head->fwRes[i].body);
	}
    }
}

Slurm_Msg_t * dupSlurmMsg(Slurm_Msg_t *sMsg)
{
    Slurm_Msg_t *dupMsg = umalloc(sizeof(*dupMsg));

    memcpy(dupMsg, sMsg, sizeof(*dupMsg));

    dupMsg->data = PSdbDup(sMsg->data);
    dupSlurmMsgHead(&dupMsg->head, &sMsg->head);

    return dupMsg;
}

void releaseSlurmMsg(Slurm_Msg_t *sMsg)
{
    if (!sMsg) return;

    PSdbDestroy(sMsg->data);
    freeSlurmMsgHead(&sMsg->head);

    ufree(sMsg);
}

void initSlurmMsgHead(Slurm_Msg_Header_t *head)
{
    memset(head, 0, sizeof(*head));
    head->version = slurmProto;
    head->flags |= SLURM_GLOBAL_AUTH_KEY;
    head->fwTreeWidth = 1;
    head->addr.family = AF_INET;
}

void freeSlurmMsgHead(Slurm_Msg_Header_t *head)
{
    if (head->fwRes) {
	for (uint16_t i = 0; i < head->fwResSize; i++) {
	    PSdbDestroy(head->fwRes[i].body);
	}
    }

    ufree(head->fwNodeList);
    ufree(head->fwAliasNetCred);
    ufree(head->fwRes);
}

void deleteMsgBufEx(Slurm_Msg_Buf_t *msgBuf, bool success, bool keepCon)
{
    if (!msgBuf) return;

    /* cleanup write selector and close socket if now unused */
    if (msgBuf->sock != -1 && Selector_isRegistered(msgBuf->sock)) {
	Selector_vacateWrite(msgBuf->sock);
	if (!Selector_isRegistered(msgBuf->sock)) close(msgBuf->sock);
    }

    /* remove a registered timer */
    if (msgBuf->timerID != -1) {
	Timer_remove(msgBuf->timerID);
    }

    /* cleanup connection if no answer is expected or message got lost */
    if (!keepCon && msgBuf->sock != -1)
	closeSlurmConEx(msgBuf->sock, success, true);

    list_del(&msgBuf->next);
    freeSlurmMsgHead(&msgBuf->head);
    freeSlurmAuth(msgBuf->auth);
    PSdbDestroy(msgBuf->body);
    ufree(msgBuf);
}

void clearMsgBufs(int sock)
{
    list_t *pos, *tmp;
    list_for_each_safe(pos, tmp, &msgBufList) {
	Slurm_Msg_Buf_t *msgBuf = list_entry(pos, Slurm_Msg_Buf_t, next);
	if (sock != -1 && msgBuf->sock != sock) continue;
	deleteMsgBufEx(msgBuf, false, sock != -1);
    }
}

Slurm_Msg_Buf_t *saveSlurmMsg(Slurm_Msg_Header_t *head, PS_SendDB_t *body,
			      Req_Info_t *req, Slurm_Auth_t *auth,
			      int sock, size_t written)
{
    mdbg(PSSLURM_LOG_COMM, "%s: save msg type %s written %zu\n",
	 __func__, msgType2String(head->type), written);

    Slurm_Msg_Buf_t *msgBuf = umalloc(sizeof(*msgBuf));
    msgBuf->sock = sock;
    msgBuf->offset = written;
    msgBuf->timerID = -1;
    msgBuf->sendRetry = 0;
    msgBuf->conRetry = 0;
    msgBuf->maxConRetry = getConfValueI(Config, "RECONNECT_MAX_RETRIES");
    msgBuf->authTime = (auth) ? time(NULL) : 0;
    msgBuf->auth = (auth) ? dupSlurmAuth(auth) : NULL;
    msgBuf->req = req;

    /* dup msg head */
    dupSlurmMsgHead(&msgBuf->head, head);

    if (msgBuf->sock < 0) {
	/* resending opens a new connection and needs authentication */
	msgBuf->head.flags &= ~SLURM_NO_AUTH_CRED;
    }

    /* save data buffer */
    msgBuf->body = PSdbNew(NULL, 0);
    if (!msgBuf->body) {
	fwarn(errno, "PSdbNew");
	if (msgBuf->auth) freeSlurmAuth(msgBuf->auth);
	freeSlurmMsgHead(&msgBuf->head);
	ufree(msgBuf);
	return NULL;
    }
    memToDataBuffer(body->buf, body->bufUsed, msgBuf->body);

    list_add_tail(&msgBuf->next, &msgBufList);

    return msgBuf;
}

bool needMsgResend(uint16_t type)
{
    switch(type) {
	case REQUEST_STEP_COMPLETE:
	case REQUEST_COMPLETE_BATCH_SCRIPT:
	case MESSAGE_TASK_EXIT:
	case RESPONSE_LAUNCH_TASKS:
	case RESPONSE_REATTACH_TASKS:
	    return true;
	case RESPONSE_PING_SLURMD:
	case MESSAGE_NODE_REGISTRATION_STATUS:
	case MESSAGE_EPILOG_COMPLETE: /* slurmctld will resend terminate req */
	case RESPONSE_ACCT_GATHER_UPDATE:
	case RESPONSE_ACCT_GATHER_ENERGY:
	case RESPONSE_JOB_ID:
	case RESPONSE_JOB_STEP_STAT:
	case RESPONSE_JOB_STEP_PIDS:
	case RESPONSE_SLURM_RC:
	case REQUEST_UPDATE_NODE:
	    return false;
    }

    flog("warning: undefined msg type %s (%u)\n", msgType2String(type), type);

    return false;
}

int resendSlurmMsg(int sock, void *msg)
{
    PS_SendDB_t data = sendDBnoFrag;
    Slurm_Msg_Buf_t *savMsg = msg;
    bool success = false;

    if (!savMsg->auth) {
	savMsg->auth = getSlurmAuth(&savMsg->head, PSdbGetBuf(savMsg->body),
				    PSdbGetUsed(savMsg->body));
	if (!savMsg->auth) {
	    flog("getting a slurm authentication token failed\n");
	    goto CLEANUP;
	}
	savMsg->authTime = time(NULL);
    }

    packSlurmMsg(&data, &savMsg->head, savMsg->body, savMsg->auth);

    size_t written;
    int ret = sendDataBuffer(sock, &data, savMsg->offset, &written);
    int eno = errno;

    savMsg->sendRetry++;
    savMsg->offset += written;

    fdbg(PSSLURM_LOG_COMM | PSSLURM_LOG_PROTO,
	 "type %s ret %i retry %u written %zu\n",
	 msgType2String(savMsg->head.type), ret, savMsg->sendRetry, written);

    if (ret == -1) {
	/* default authTime is 300 (= default TTL of munge cred) */
	if (time(NULL) - savMsg->authTime
	    > getConfValueI(Config, "RESEND_TIMEOUT")) {
	    flog("timeout, drop %s\n", msgType2String(savMsg->head.type));
	    goto CLEANUP;
	}

	if (!written) {
	    if (eno == EAGAIN || eno == EINTR) return 0;
	    fwarn(eno, "error on %s", msgType2String(savMsg->head.type));
	    goto CLEANUP;
	}
	return 0;
    } else {
	/* all data has been written */
	success = true;
	flog("success on %s\n", msgType2String(savMsg->head.type));
    }

CLEANUP:
    deleteMsgBuf(savMsg, success);

    return 0;
}

static void handleReconTimeout(int timerId, void *data)
{
    Slurm_Msg_Buf_t *savedMsg = data;

    if (savedMsg->sock == -1) {
	/* try to connect to slurmctld */
	savedMsg->sock = openSlurmctldCon(savedMsg->req);

	if (savedMsg->sock == -1) {
	    flog("connection attempt %u of %u to slurmctld to re-send msg %s"
		 " failed\n", savedMsg->conRetry +1, savedMsg->maxConRetry,
		 msgType2String(savedMsg->head.type));

	    if (savedMsg->maxConRetry == -1) {
		savedMsg->conRetry++;
		return;
	    }

	    if (++savedMsg->conRetry >= savedMsg->maxConRetry) {
		flog("max reconnect attempts (%i) reached, dropping msg %s\n",
		     savedMsg->conRetry, msgType2String(savedMsg->head.type));

		/* drop the saved msg and free request only here if
		 * the connection could not be opened; otherwise req
		 * will become part of the connection */
		ufree(savedMsg->req);
		deleteMsgBuf(savedMsg, false);
	    }
	    return;
	}
    }

    /* non blocking write */
    PSCio_setFDblock(savedMsg->sock, false);

    /* remove the timer */
    Timer_remove(timerId);
    savedMsg->timerID = -1;

    /* let the resend function handle it */
    Selector_awaitWrite(savedMsg->sock, resendSlurmMsg, savedMsg);
}

int setReconTimer(Slurm_Msg_Buf_t *savedMsg)
{
    struct timeval timeout = {0, 0};

    timeout.tv_sec = getConfValueI(Config, "RECONNECT_TIME");

    savedMsg->timerID = Timer_registerEnhanced(&timeout,
					       handleReconTimeout, savedMsg);

    if (savedMsg->timerID == -1) flog("setting resend timer failed\n");

    return savedMsg->timerID;
}

void initHeadID(Head_ID_t *hID)
{
    hID->sluid = 0;
    hID->jobid = NO_VAL;
    hID->stepid = NO_VAL;
    hID->stepHetComp = NO_VAL;
}
