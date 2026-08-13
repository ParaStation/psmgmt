/*
 * ParaStation
 *
 * Copyright (C) 2014-2021 ParTec Cluster Competence Center GmbH, Munich
 * Copyright (C) 2021-2026 ParTec AG, Munich
 *
 * This file may be distributed under the terms of the Q Public License
 * as defined in the file LICENSE.QPL included in the packaging of this
 * file.
 */
#include "pluginforwarder.h"

#include <arpa/inet.h>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <syslog.h>
#include <sys/resource.h>  // IWYU pragma: keep
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include "pscio.h"
#include "pscommon.h"
#include "pslog.h"
#include "psstrv.h"
#include "selector.h"
#include "timer.h"
#include "pluginhelper.h"
#include "pluginmalloc.h"
#include "pluginlog.h"

#include "psidutil.h"
#include "psidclient.h"
#include "psidcomm.h"
#include "psidhook.h"
#include "psidspawn.h"
#include "psidsignal.h"
#include "psidtask.h"

/** Default grace time before sending SIGKILL */
#define DEFAULT_GRACE_TIME 3

/* ----- Data handling (used in mother but data passed to forwarder) ----- */

Forwarder_Data_t *ForwarderData_new(void)
{
    Forwarder_Data_t *fw = calloc(1, sizeof(*fw));
    if (fw) {
	fw->childRerun = 1;
	fw->rerunPause = 1;
	fw->tid = -1;
	fw->pTid = -1;
	fw->loggerTid = -1;
	fw->rank = -1;
	fw->exitRcvd = false;
	fw->stdIn[0] = -1;
	fw->stdIn[1] = -1;
	fw->stdOut[0] = -1;
	fw->stdOut[1] = -1;
	fw->stdErr[0] = -1;
	fw->stdErr[1] = -1;
	fw->oeOut[0] = -1;
	fw->oeOut[1] = -1;
	fw->oeErr[0] = -1;
	fw->oeErr[1] = -1;
	fw->hideFWctrlMsg = true;
	fw->hideCCError = true;
	fw->fwChildOE = false;
	fw->jailChild = false;
	fw->omitSPAWNSUCCESS = false;
    }

    return fw;
}

void ForwarderData_delete(Forwarder_Data_t *fw)
{
    if (!fw) return;

    ufree(fw->pTitle);
    ufree(fw->jobID);
    ufree(fw->userName);
    free(fw);
}

/* ----------------------- Stuff used in forwarder ----------------------- */

/** Description of the local forwarder */
static Forwarder_Data_t *fwData = NULL;

/** Description of the local task */
static PStask_t *fwTask;

/** Flag to be set to true when first kill phase is started */
static bool killAllChildren = false;

/** Flag indicating if SIGTERM was already sent */
static bool sentHardKill = false;

/** Flag indicating SIGCHLD was received */
static bool sigChild = false;

/** Flag indication child's wall-time limit is reached */
static bool jobTimeout = false;

/** Flag indicating forwarder is shutting down */
static bool fwShutdown = false;

static struct timeval childStart;

ssize_t sendMsgToMother(DDTypedBufferMsg_t *msg)
{
    return PSCio_sendP(fwTask->fd, msg, msg->header.len);
}

static void handleGraceTime(Forwarder_Data_t *fw)
{
    int grace = fw->graceTime ? fw->graceTime : DEFAULT_GRACE_TIME;

    killAllChildren = true;
    alarm(grace);
}

static void doKillChild(pid_t pid, int sig, bool session)
{
    if (session) {
	fwData->killSession(pid, sig);
    } else {
	pskill(pid, sig, 0);
    }
}

static void killForwarderChild(Forwarder_Data_t *fw, int sig, char *reason,
			       bool session)
{
    if (!fw && !(fw = fwData)) return;
    int grace = fw->graceTime ? fw->graceTime : DEFAULT_GRACE_TIME;

    if (fw->cSid < 1 || fw->cPid < 1) return;

    pluginflog("signal %u to sid %i (job %s) grace %i%s%s\n", sig, fw->cSid,
	       fw->jobID ? fw->jobID : "<?>", grace,
	       reason ? " reason: " : "", reason ? reason : "");

    if (sig == SIGTERM) {
	/* let children being debugged continue */
	doKillChild(fw->cSid, SIGCONT, session);

	doKillChild(fw->cSid, sig, session);
	killAllChildren = true;
	alarm(grace);
    } else {
	doKillChild(fw->cSid, sig, session);
    }
}

static void handleLocalShutdown(Forwarder_Data_t *fw)
{
    fwShutdown = true;
    if (fw->cSid < 1) {
	sigChild = true;
	Selector_startOver();
    } else {
	killForwarderChild(fw, SIGTERM, "local shutdown", true);
    }
}

static void handleFinACK(Forwarder_Data_t *fw)
{
    Selector_startOver();
}

static int handleMthrSock(int fd, void *info)
{
    Forwarder_Data_t *fw = info;
    int32_t signal;

    DDTypedBufferMsg_t msg; /* ensure we'll have enough space */
    ssize_t ret = PSCio_recvMsg(fd, (DDBufferMsg_t *)&msg);
    if (!ret || (ret == -1 && errno == ECONNRESET)) {
	/* socket is closed unexpectedly */
	handleLocalShutdown(fw);
	return 0;
    } else if (ret < 0) {
	pluginfwarn(errno, "PSCio_recvMsg()");
	return 0;
    }

    if (fw->hideCCError && msg.header.type == PSP_CC_ERROR) return 0;

    if (!fw->hideFWctrlMsg || msg.header.type != PSP_PF_MSG
	|| msg.type > PLGN_TYPE_LAST) {
	if (fw->handleMthrMsg && fw->handleMthrMsg(&msg, fw)) return 0;
    }

    switch (msg.header.type) {
    case PSP_CC_ERROR:
	return 0;                  /* ignore */
    }

    /* messages not handled yet must be PSP_PF_MSG */
    if (msg.header.type != PSP_PF_MSG) {
	pluginflog("unexpected message %s from %s (type %d)\n",
		   PSP_printMsg(msg.header.type),
		   PSC_printTID(msg.header.sender), msg.type);
	return -1;
    }

    size_t used = 0;
    switch(msg.type) {
    case PLGN_SIGNAL_CHLD:
	PSP_getTypedMsgBuf(&msg, &used, "signal", &signal, sizeof(signal));
	killForwarderChild(fw, signal, "signal child", true);
	break;
    case PLGN_START_GRACE:
	handleGraceTime(fw);
	break;
    case PLGN_SHUTDOWN:
	handleLocalShutdown(fw);
	break;
    case PLGN_FIN_ACK:
	handleFinACK(fw);
	break;
    default:
	pluginflog("invalid cmd %i from %s\n", msg.type,
		   PSC_printTID(msg.header.sender));
    }

    return 0;
}

/**
 * @brief Signal handler for SIGCHLD
 *
 * Handle SIGCHLD signals delivered via a signalfd. @fd is the actual
 * file descriptor used to deliver the actual signal, @a info is
 * ignored and just provided for compatibility with the Selector
 * facility. This function is basically used to escape from Swait()
 * when a signal arrives. For this @ref Selector_startOver() is called
 * within this function.
 *
 * @param fd File descriptor used to deliver the signal
 *
 * @param info Not used, required by selector facility
 *
 * @return Always return 0
 */
static int handleSignalFd(int fd, void *info)
{
    Forwarder_Data_t *fw = info;

    struct signalfd_siginfo sigInfo;
    if (read(fd, &sigInfo, sizeof(sigInfo)) < 0) {
	pluginfwarn(errno, "read()");
    }

    if (sigInfo.ssi_signo == SIGCHLD && (pid_t)sigInfo.ssi_pid == fw->cPid) {
	sigChild = true;
	Selector_startOver();
    }

    return 0;
}

/**
 * @brief Forwarder's signal handler
 *
 * Handle various signals that might be received by a forwarder
 * process. Currently this includes SIGTERM, SIGALRM, and SIGPIPE.
 *
 * @param sig Signal to handle
 *
 * @return No return value
 */
static void signalHandler(int sig)
{
    switch (sig) {
    case SIGTERM:
	fwShutdown = true;
	if (sentHardKill) return;

	/* kill the child */
	killForwarderChild(fwData, SIGTERM, "received SIGTERM", false);
	break;
    case SIGALRM:
	/* reset possible alarms */
	alarm(0);

	fwShutdown = true;
	if (killAllChildren && fwData->cSid > 0) {
	    /* second kill phase, do it the hard way now */
	    pluginflog("SIGKILL to sid %i (job %s)\n", fwData->cSid,
		       fwData->jobID ? fwData->jobID : "<?>");
	    /* warning: don't use killSession() in the signal handler.
	     * Double entry of killSession() can lead to corrupt memory! */
	    /* warning: don't use pskill() here. SIGCHLD of the
	     * fork()ed killer might interfere with the child's
	     * SIGCHLD and we kill with uid 0 anyhow */
	    kill(-fwData->cSid, SIGKILL);
	    sentHardKill = true;
	} else {
	    jobTimeout = true;
	    killForwarderChild(fwData, SIGTERM, "timeout", false);
	}
	break;
    case SIGPIPE:
	pluginflog("SIGPIPE\n");
	break;
    }
}

static bool initForwarder(int motherFD, Forwarder_Data_t *fw)
{
    Selector_init(NULL);
    Timer_init(NULL);

    PSC_setSigHandler(SIGALRM, signalHandler);
    PSC_setSigHandler(SIGTERM, signalHandler);
    PSC_setSigHandler(SIGPIPE, signalHandler);

    int32_t pluginMask = 0;
    if (isPluginLoggerInitialized()) {
	pluginMask = getPluginLoggerMask();
	finalizePluginLogger();
    }

    /* Reset connection to syslog */
    closelog();
    openlog("psid", LOG_PID|LOG_CONS, LOG_DAEMON);

    /* overwrite proc title */
    if (fw->pTitle) {
	PSC_setProcTitle(PSID_argc, PSID_argv, fw->pTitle, 0);
	initPluginLogger(fw->pTitle, NULL);
    } else {
	initPluginLogger("psidfw", NULL);
    }
    maskPluginLogger(pluginMask);

    Selector_register(motherFD, handleMthrSock, fw);

    if (fw->rank < -1) PSLog_init(motherFD, fw->rank, 2);

    PSID_blockSig(SIGALRM, true);

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    PSID_blockSig(SIGCHLD, true);
    int signalFD = signalfd(-1, &mask, 0);
    if (signalFD == -1) {
	pluginfwarn(errno, "signalfd()");
	return false;
    }
    if (Selector_register(signalFD, handleSignalFd, fw)) {
	pluginfwarn(errno, "Selector_register(signalFD)");
	return false;
    }

    return true;
}

/**
 * @brief Initialize a child process.
 *
 * Initialize a child process and move it to its own session. The
 * child's forwarder process waits to received the session ID via the
 * controlling file descriptor @a controlFD. The intended shape of the
 * forwarder process and its child is described within the forwarder
 * structure @a fw.
 *
 * @param controlFD File descriptor to submit the session ID
 *
 * @param fw Forwarder structure describing the forwarder and its child
 *
 * @return No return value.
 */
static void initChild(int controlFD, Forwarder_Data_t *fw)
{
    /* needed or ioctl(TIOCSCTTY) will fail! */
    fw->cSid = setsid();
    if (fw->cSid == -1) {
	pluginflog("setsid() failed\n");
	exit(1);
    }

    /* send sid to forwarder */
    ssize_t written = PSCio_sendF(controlFD, &fw->cSid, sizeof(fw->cSid));
    if (written != sizeof(pid_t)) {
	pluginflog("failed writing child's sid\n");
	exit(1);
    }

    /* close all fd, except the ones we still require */
    long maxFD = sysconf(_SC_OPEN_MAX);
    for (int fd = STDERR_FILENO + 1; fd < maxFD; fd++) {
	if (fd == fw->stdIn[0] || fd == fw->stdIn[1]
	    || fd == fw->stdOut[1] || fd == fw->stdErr[1] ) continue;
	if (fd == fw->oeOut[1] || fd == fw->oeErr[1] ) continue;
	/* Close file descriptors if the pluginforwarder opened
	 * them (see openOEpipes()). Plugins like psslurm might have
	 * ownership otherwise and are responsible for the cleanup. */
	if (!fw->fwChildOE
	    && (fd == fw->stdOut[0] || fd == fw->stdErr[0])) continue;
	close(fd);
    }

    if (fw->fwChildOE) {
	/* redirect stdout */
	if (dup2(fw->oeOut[1], STDOUT_FILENO) == -1) {
	    pluginfwarn(errno, "dup2(%i) failed", fw->oeOut[1]);
	    exit(1);
	}
	close(fw->oeOut[1]);
	/* redirect stderr */
	if (dup2(fw->oeErr[1], STDERR_FILENO) == -1) {
	    pluginfwarn(errno, "dup2(%i) failed", fw->oeErr[1]);
	    exit(1);
	}
	close(fw->oeErr[1]);
    }

    /* restore signal handler */
    PSC_setSigHandler(SIGALRM, SIG_DFL);
    PSC_setSigHandler(SIGTERM, SIG_DFL);
    PSC_setSigHandler(SIGCHLD, SIG_DFL);
    PSC_setSigHandler(SIGPIPE, SIG_DFL);

    /* unblock blocked signals */
    PSID_blockSig(SIGCHLD, false);
    PSID_blockSig(SIGALRM, false);
}

/**
 * @brief Forwarder's main loop
 *
 * Main loop to be executed for the forwarder described by the
 * structure @a fw.
 *
 * @param fw Forwarder structure to be handled
 *
 * @return No return value.
 */
static void forwarderLoop(Forwarder_Data_t *fw)
{
    /* set timeout */
    if (fw->timeoutChild > 0) alarm(fw->timeoutChild);

    /* enable signals again */
    PSID_blockSig(SIGALRM, false);

    int timeout = (fw->cPid == -1) ? 1 : -1;
    while (!sigChild) {
	if (Swait(timeout) < 0 && errno != EINTR) {
	    pluginfwarn(errno, "Swait()");
	    killForwarderChild(fw, SIGKILL, "Swait() error", true);
	    break;
	}
	/* don't wait for non-existing child */
	if (fw->cPid == -1) break;
    }
}

/**
 * @brief Make sure all children are dead and request the mother to close the
 * main connection.
 *
 * @return No return value.
 */
static void forwarderExit(Forwarder_Data_t *fw)
{
    PSID_blockSig(SIGALRM, true);
    PSID_blockSig(SIGTERM, true);

    /* reset possible alarms */
    alarm(0);

    /* make sure all children are dead */
    if (fw->cSid > 0) fw->killSession(fw->cSid, SIGKILL);
}

static void sendChildInfo(Forwarder_Data_t *fw)
{
    DDTypedBufferMsg_t msg = {
	.header = {
	    .type = PSP_PF_MSG,
	    .dest = PSC_getTID(-1,0),
	    .sender = PSC_getMyTID(),
	    .len = 0, },
	.type = PLGN_CHILD };
    PSP_putTypedMsgBuf(&msg, "childPID", &fw->cPid, sizeof(fw->cPid));
    PSP_putTypedMsgBuf(&msg, "childSID", &fw->cSid, sizeof(fw->cSid));

    sendMsgToMother(&msg);
}

static void sendAccInfo(Forwarder_Data_t *fw, int32_t status,
			struct rusage *rusage)
{
    DDTypedBufferMsg_t accMsg = {
	.header = {
	    .type = PSP_CD_ACCOUNT,
	    .sender = PSC_getMyTID(),
	    .dest = PSC_getTID(-1, 0),
	    .len = 0, },
	.type = PSP_ACCOUNT_END };

    PStask_ID_t logger = -1; /* ignored in psaccount */
    PSP_putTypedMsgBuf(&accMsg, "loggerTID", &logger, sizeof(logger));
    int32_t rank = -1; /* ignored in psaccount */
    PSP_putTypedMsgBuf(&accMsg, "rank", &rank, sizeof(rank));
    uid_t uid = -1; /* ignored in psaccount */
    PSP_putTypedMsgBuf(&accMsg, "uid", &uid, sizeof(uid));
    gid_t gid = -1; /* ignored in psaccount */
    PSP_putTypedMsgBuf(&accMsg, "gid", &gid, sizeof(gid));
    PSP_putTypedMsgBuf(&accMsg, "cPID", &fw->cPid, sizeof(fw->cPid));
    PSP_putTypedMsgBuf(&accMsg, "rusage", rusage, sizeof(*rusage));
    uint64_t pSize = sysconf(_SC_PAGESIZE) < 0 ? 0 : sysconf(_SC_PAGESIZE);
    PSP_putTypedMsgBuf(&accMsg, "pagesize", &pSize, sizeof(pSize));

    /* wall-time used by child */
    struct timeval now, wTime;
    gettimeofday(&now, NULL);
    timersub(&now, &childStart, &wTime);
    PSP_putTypedMsgBuf(&accMsg, "walltime", &wTime, sizeof(wTime));

    PSP_putTypedMsgBuf(&accMsg, "status", &status, sizeof(status));
    int32_t ext = 0;
    PSP_putTypedMsgBuf(&accMsg, "extended flag", &ext, sizeof(ext));

    if (accMsg.header.len > BufTypedMsgSize) {
	pluginflog("accMsg to large to append\n");
	return;
    }

    /* Put message into envelope */ // @todo think about sending directly
    DDTypedBufferMsg_t msg = {
	.header = {
	    .type = PSP_PF_MSG,
	    .dest = PSC_getTID(-1,0),
	    .sender = PSC_getMyTID(),
	    .len = 0, },
	.type = PLGN_ACCOUNT };
    PSP_putTypedMsgBuf(&msg, "account message", &accMsg, accMsg.header.len);

    sendMsgToMother(&msg);
}

/**
 * @brief Send exit code for a fw operation
 *
 * During its lifetime the pluginforwarder executes different
 * operations. This includes various hooks and function calls. Those
 * might be executed at initialization before a potential child is
 * started or later after the child is already gone. If an operation
 * fails, this function can be used to send the exit code @a ecode
 * hinting at the problem from the pluginforwarder to the main
 * psid. To identify the failed operation a @a type is included in the
 * message. See @ref FW_RC_Types_t for possible operation types.
 *
 * @param type Type of the operation that failed
 *
 * @param ecode Operation's exit code to send
 */
static void sendCodeInfo(FW_RC_Types_t type, int32_t ecode)
{
    DDTypedBufferMsg_t msg = {
	.header = {
	    .type = PSP_PF_MSG,
	    .dest = PSC_getTID(-1,0),
	    .sender = PSC_getMyTID(),
	    .len = 0, },
	.type = PLGN_EXITCODE };
    PSP_putTypedMsgBuf(&msg, "code type", &type, sizeof(type));
    PSP_putTypedMsgBuf(&msg, "exit code", &ecode, sizeof(ecode));

    sendMsgToMother(&msg);
}

static void sendExitInfo(int32_t estatus)
{
    DDTypedBufferMsg_t msg = {
	.header = {
	    .type = PSP_PF_MSG,
	    .dest = PSC_getTID(-1,0),
	    .sender = PSC_getMyTID(),
	    .len = 0, },
	.type = PLGN_EXITSTATUS };
    PSP_putTypedMsgBuf(&msg, "exit status", &estatus, sizeof(estatus));

    sendMsgToMother(&msg);
}

static void sendFin(void)
{
    DDTypedBufferMsg_t msg = {
	.header = {
	    .type = PSP_PF_MSG,
	    .dest = PSC_getTID(-1,0),
	    .sender = PSC_getMyTID(),
	    .len = 0, },
	.type = PLGN_FIN };
    PSP_putTypedMsgBuf(&msg, "dummy data", NULL, 0);

    sendMsgToMother(&msg);
}

static int handleChildOE(int fd, void *info)
{
    Forwarder_Data_t *fw = info;

    /* read from child */
    char buf[1024];
    ssize_t size = PSCio_recvBuf(fd, buf, sizeof(buf)-1);
    if (size <= 0) {
	Selector_remove(fd);
	close(fd);
	/* prepare for a potential next round with fwChildOE == true */
	if (fd == fw->oeOut[0]) fw->oeOut[0] = -1;
	if (fd == fw->oeErr[0]) fw->oeErr[0] = -1;
	return 0;
    }
    buf[size] = '\0';

    /* send to mother */
    DDTypedBufferMsg_t msg = {
	.header = {
	    .type = PSP_PF_MSG,
	    .dest = PSC_getTID(-1,0),
	    .sender = PSC_getMyTID(),
	    .len = 0, },
	.type = (fd == fw->oeOut[0] ? PLGN_STDOUT : PLGN_STDERR) };
    /* Add data chunk including its length mimicking addString */
    uint32_t len = htonl(PSP_strLen(buf));
    PSP_putTypedMsgBuf(&msg, "len", &len, sizeof(len));
    PSP_putTypedMsgBuf(&msg, "data", buf, PSP_strLen(buf));

    sendMsgToMother(&msg);

    return 0;
}

static void monitorOEpipes(Forwarder_Data_t *fw)
{
    close(fw->oeOut[1]);
    if (Selector_register(fw->oeOut[0], handleChildOE, fw) < 0) {
	pluginflog("failed to register fd %i\n", fw->oeOut[0]);
    }

    close(fw->oeErr[1]);
    if (Selector_register(fw->oeErr[0], handleChildOE, fw) < 0) {
	pluginflog("failed to register fd %i\n", fw->oeErr[0]);
    }
}

static bool openOEpipes(Forwarder_Data_t *fw)
{
    if (fw->oeOut[0] != -1) {
	if (Selector_isRegistered(fw->oeOut[0])) Selector_remove(fw->oeOut[0]);
	close(fw->oeOut[0]);
    }
    if (fw->oeErr[0] != -1) {
	if (Selector_isRegistered(fw->oeErr[0])) Selector_remove(fw->oeErr[0]);
	close(fw->oeErr[0]);
    }

    /* stdout */
    if (pipe(fw->oeOut) == -1) {
	pluginfwarn(errno, "pipe(stdout) for job %s", fw->jobID);
	return false;
    }
    /* stderr */
    if (pipe(fw->oeErr) == -1) {
	pluginfwarn(errno, "pipe(stderr) for job %s", fw->jobID);
	/* no need to cleanup fw->oeOut file descriptors, we exit() anyhow */
	return false;
    }
    return true;
}

static bool execFWhooks(Forwarder_Data_t *fw)
{
    /* initialize as root */
    if (fw->hookFWInit) {
	int ret = fw->hookFWInit(fw);
	if (ret) {
	    pluginflog("hookFWInit failed with %d\n", ret);
	    sendCodeInfo(RC_HOOK_FW_INIT, ret);
	    return false;
	}
    }

    /* jail myself and all my children */
    pid_t pid = getpid();
    if (fw->jailChild) {
	int ret = PSIDhook_call(PSIDHOOK_JAIL_CHILD, &pid);
	if (ret < 0) {
	    pluginflog("hook PSIDHOOK_JAIL_CHILD failed\n");
	    sendCodeInfo(RC_HOOK_JAIL_CHILD, ret);
	    return false;
	}
    }

    /* optional switch user */
    if (fw->uID != getuid() || fw->gID != getgid()) {
	if (!switchUser(fw->userName, fw->uID, fw->gID)) {
	    pluginflog("switchUser() failed\n");
	    sendCodeInfo(RC_CMD_SWITCH_USER, -1);
	    return false;
	}
    }

    /* more initialization, now that we might act as user */
    if (fw->hookFWInitUser) {
	int ret = fw->hookFWInitUser(fw);
	if (ret) {
	    pluginflog("hookFWInitUser failed with %d\n", ret);
	    sendCodeInfo(RC_HOOK_FW_INIT_USER, ret);
	    return false;
	}
    }

    return true;
}

static void execPluginForwarder(PStask_t *task)
{
    fwTask = task;
    /* fetch Forwarder_Data_t information before info list gets destructed */
    fwData = PStask_infoGet(task, TASKINFO_FORWARDER);
    if (!fwData) {
	pluginflog("no forwarder data at task %s\n", PSC_printTID(task->tid));
	exit(1);
    }

    /* cleanup daemon memory and reset global facilities */
    PSID_clearMem(false);

    if (!initForwarder(fwTask->fd, fwData)) {
	pluginflog("initForwarder failed\n");
	exit(1);
    }

    if (!execFWhooks(fwData)) {
	pluginflog("forwarder hooks failed\n");
	exit(-1);
    }

    int status = 0, round = 1;
    while (!fwShutdown &&
	   (fwData->childRerun == FW_CHILD_INFINITE
	    || round <= fwData->childRerun)) {

	if (fwData->childFunc) {
	    /* setup output/error pipes */
	    if (fwData->fwChildOE) {
		if (!openOEpipes(fwData)) {
		    pluginflog("initialize child STDOUT/STDERR failed\n");
		    exit(-1);
		}
	    }

	    /* open control fds */
	    int controlFDs[2];
	    if (socketpair(PF_UNIX, SOCK_STREAM, 0, controlFDs) < 0) {
		pluginfwarn(errno, "socketpair(controlFDs)");
		break;
	    }

	    /* ensure Swait() is called */
	    sigChild = false;

	    /* fork child */
	    fwData->cPid = fork();
	    if (fwData->cPid  < 0) {
		pluginfwarn(errno, "fork()");
		if (fwData->childRerun != FW_CHILD_INFINITE) exit(3);
		/* controlFDs get useless without child */
		close(controlFDs[0]);
		close(controlFDs[1]);
		/* retry forking after short pause */
		if (fwData->rerunPause > 0) sleep(fwData->rerunPause);
	    } else if (!fwData->cPid) {
		/* newly spawned child */
		close(controlFDs[0]);
		initChild(controlFDs[1], fwData);
		fwData->childFunc(fwData, round);

		/* never reached */
		exit(1);
	    } else {
		/* read sid of child */
		close(controlFDs[1]);
		ssize_t read = PSCio_recvBuf(controlFDs[0], &fwData->cSid,
					     sizeof(pid_t));
		close(controlFDs[0]);
		if (read != sizeof(pid_t)) {
		    pluginflog("reading childs sid failed\n");
		    pskill(fwData->cPid, SIGKILL, 0);
		}
		gettimeofday(&childStart, NULL);

		sendChildInfo(fwData);
	    }
	}

	if (fwData->fwChildOE) monitorOEpipes(fwData);
	if (fwData->hookLoop) {
	    int ret = fwData->hookLoop(fwData);
	    if (ret) {
		pluginflog("forwarder hook loop failed %i\n", ret);
		sendCodeInfo(RC_HOOK_FW_LOOP, ret);
		exit(-1);
	    }
	}

	forwarderLoop(fwData);

	struct rusage rusage;
	if (fwData->childFunc && fwData->cPid > 0) {
	    int childStatus, res = wait4(fwData->cPid, &childStatus, 0, &rusage);
	    if (res == -1) {
		pluginfwarn(errno, "wait4(%d)", fwData->cPid);
		childStatus = 1;
	    } else if (fwData->accounted) {
		sendAccInfo(fwData, childStatus, &rusage);
	    }
	    sendExitInfo(childStatus);
	    fwData->chldExitStatus = childStatus;
	}
	/* check for timeout */
	if (jobTimeout) {
	    pluginflog("child timed out\n");
	    status = -4;
	}

	if (status || fwData->chldExitStatus) break;
	round++;
    }

    /* cancel timeout */
    alarm(0);

    sendFin();

    /* make sure handling all data, after child is gone + wait for FinACK */
    Swait(1000);

    if (fwData->hookFinalize) {
	int ret = fwData->hookFinalize(fwData);
	if (ret) {
	    pluginflog("forwarder hook finalize failed %i\n", ret);
	    sendCodeInfo(RC_HOOK_FW_FINALIZE, ret);
	    exit(-1);
	}
    }

    /* cleanup */
    forwarderExit(fwData);

    exit(status);
}

/* ----------------- Functions to be executed in mother ------------------ */

static void sigChldCB(int estatus, PStask_t *task)
{
    Forwarder_Data_t *fw = PStask_infoGet(task, TASKINFO_FORWARDER);

    pluginfdbg(PLUGIN_LOG_FW, "forwarder");
    if (fw) plugindbg(PLUGIN_LOG_FW, " %s (jobID %s)", fw->pTitle,
		      fw->jobID ? fw->jobID : "<?>");
    plugindbg(PLUGIN_LOG_FW, " TID %s returns %d\n",
	      PSC_printTID(task->tid), estatus);

    if (fw) fw->fwExitStatus = estatus;

    if (task->fd == -1) {
	if (fw && fw->callback) fw->callback(fw->fwExitStatus, fw);
	PStask_infoRemove(task, TASKINFO_FORWARDER, fw);
	ForwarderData_delete(fw);
    } else {
	/* sigChldCB() to be removed from task in caller */
	/* wait for connection to close */
    }
}

static void handleChildStart(Forwarder_Data_t *fw, DDTypedBufferMsg_t *msg)
{
    size_t used = 0;
    PSP_getTypedMsgBuf(msg, &used, "childPID", &fw->cPid, sizeof(fw->cPid));
    PSP_getTypedMsgBuf(msg, &used, "childSID", &fw->cSid, sizeof(fw->cSid));

    if (fw->hookChild) {
	fw->hookChild(fw, PSC_getPID(msg->header.sender), fw->cPid, fw->cSid);
    }

    pluginfdbg(PLUGIN_LOG_FW, "fwTID %s childPid %i childSid %i\n",
	       PSC_printTID(msg->header.sender), fw->cPid, fw->cSid);
}

static void handleChildCode(Forwarder_Data_t *fw, DDTypedBufferMsg_t *msg)
{
    size_t used = 0;

    PSP_getTypedMsgBuf(msg, &used, "type", &fw->rcType, sizeof(fw->rcType));
    PSP_getTypedMsgBuf(msg, &used, "code", &fw->rcCode, sizeof(fw->rcCode));

    pluginfdbg(PLUGIN_LOG_FW, "ecode %i type %i\n", fw->rcCode, fw->rcType);
}

static void handleChildExit(Forwarder_Data_t *fw, DDTypedBufferMsg_t *msg)
{
    size_t used = 0;
    PSP_getTypedMsgBuf(msg, &used, "exit status", &fw->chldExitStatus,
		       sizeof(fw->chldExitStatus));
    fw->exitRcvd = true;

    pluginfdbg(PLUGIN_LOG_FW, "estatus %i\n", fw->chldExitStatus);
}

static void handleChildFin(PStask_ID_t sender)
{
    DDTypedMsg_t msg = {
	.header = {
	    .type = PSP_PF_MSG,
	    .dest = sender,
	    .sender = PSC_getMyTID(),
	    .len = sizeof(msg) },
	.type = PLGN_FIN_ACK };
    sendMsg(&msg);

    pluginfdbg(PLUGIN_LOG_FW, "%s finalized\n", PSC_printTID(sender));
}

/**
 * @brief Handle socket connected to a forwarder
 *
 * Handle the socket @a fd connected to a forwarder. @a info is
 * expected to point to the task structure describing the forwarder to
 * receive a message from.
 *
 * @param fd Socket connected to a forwarder
 *
 * @param info Pointer to the task structure describing the forwarder
 *
 * @return Always return 0
 */
static int handleFwSock(int fd, void *info)
{
    PStask_t *task = info;
    Forwarder_Data_t *fw = PStask_infoGet(task, TASKINFO_FORWARDER);

    DDTypedBufferMsg_t msg; /* ensure we'll have enough space */
    if (!PSIDclient_recv(fd, (DDBufferMsg_t *)&msg)) {
	if (!task->sigChldCB) {
	    /* SIGCHLD already received */
	    if (fw && fw->callback) fw->callback(fw->fwExitStatus, fw);

	    PStask_infoRemove(task, TASKINFO_FORWARDER, fw);
	    ForwarderData_delete(fw);
	}
	PSIDclient_delete(fd);
	return 0;
    }

    if (!fw->hideFWctrlMsg || msg.header.type != PSP_PF_MSG
	|| msg.type > PLGN_TYPE_LAST) {
	if (fw->handleFwMsg && fw->handleFwMsg(&msg, fw)) return 0;
    } else if (fw->fwChildOE
	       && (msg.type == PLGN_STDOUT || msg.type == PLGN_STDERR)) {
	/* forward child STDOUT/STDERR if requested or drop */
	if (fw->handleFwMsg) fw->handleFwMsg(&msg, fw);
	return 0;
    }

    /* messages not handled yet must be PSP_PF_MSG */
    if (msg.header.type != PSP_PF_MSG) {
	pluginflog("unexpected message %s from %s (type %d)\n",
		  PSP_printMsg(msg.header.type),
		  PSC_printTID(msg.header.sender), msg.type);
	return 0;
    }

    switch (msg.type) {
    case PLGN_CHILD:
	handleChildStart(fw, &msg);
	break;
    case PLGN_ACCOUNT:
	PSID_handleMsg((DDBufferMsg_t *) msg.buf);
	break;
    case PLGN_EXITCODE:
	handleChildCode(fw, &msg);
	break;
    case PLGN_EXITSTATUS:
	handleChildExit(fw, &msg);
	break;
    case PLGN_FIN:
	handleChildFin(msg.header.sender);
	break;
    default:
	pluginflog("invalid cmd %i from %s\n", msg.type,
		   PSC_printTID(msg.header.sender));
    }

    return 0;
}

bool startForwarder(Forwarder_Data_t *fw)
{
    if (!fw) {
	pluginflog("no forwarder defined\n");
	return false;
    }
    if (!fw->killSession) {
	pluginflog("no killSessions() given\n");
	return false;
    }

    PStask_t *task = PStask_new();

    task->group = TG_PLUGINFW;
    task->ptid = fw->pTid != -1 ? fw->pTid : PSC_getMyTID();
    if (fw->loggerTid != -1) task->loggertid = fw->loggerTid;
    if (fw->rank != -1) task->rank = fw->rank;
    task->uid = fw->uID;
    task->gid = fw->gID;
    PStask_infoAdd(task, TASKINFO_FORWARDER, fw);
    task->argV = strvNew(NULL);
    if (!strvInitialized(task->argV)) {
	pluginflog("out of memory\n");
	goto ERROR;
    }
    strvAdd(task->argV, fw->pTitle);
    if (fw->jobID) strvAdd(task->argV, fw->jobID);
    task->sigChldCB = sigChldCB;

    /* start the new forwarder */
    if (PSIDspawn_localTask(task, execPluginForwarder, handleFwSock)) {
	pluginflog("creating forwarder %s failed\n", fw->pTitle);
	goto ERROR;
    }
    fw->tid = task->tid;
    if (fw->pTid != -1 && !fw->omitSPAWNSUCCESS) {
	/* tell parent (if any) about the spawn */
	DDErrorMsg_t msg = {
	    .header = {
		.type = PSP_CD_SPAWNSUCCESS,
		.dest =fw->pTid,
		.sender = task->tid,
		.len = sizeof(msg) },
	    .request = task->rank,
	    .error = task->jobRank, };
	/* this message might need to be handled locally */
	if (PSC_getID(msg.header.dest) == PSC_getMyID()) {
	    PSID_handleMsg((DDBufferMsg_t *)&msg);
	} else {
	    sendMsg(&msg);
	}
    }

    return true;

ERROR:
    PStask_infoRemove(task, TASKINFO_FORWARDER, fw);
    PStask_delete(task);
    return false;
}

bool signalForwarderChild(Forwarder_Data_t *fw, int sig)
{
    if (fw && fw->cSid > 0) {
	fw->killSession(fw->cSid, sig);
	pluginflog("session %i signal %i\n", fw->cSid, sig);

	/* Trigger the forwarder itself, too */
	if ((sig == SIGTERM || sig == SIGKILL) && fw->tid > 0) {
	    pskill(PSC_getPID(fw->tid), SIGTERM, 0);
	}
	return true;
    } else if (fw && fw->tid != -1 && PSC_getPID(fw->tid)) {
	PStask_t *fwTask = PStasklist_find(&managedTasks, fw->tid);
	if (fwTask && fwTask->fd != -1) {
	    DDTypedBufferMsg_t msg = {
		.header = {
		    .type = PSP_PF_MSG,
		    .dest = fw->tid,
		    .sender = PSC_getMyTID(),
		    .len = 0, },
		.type = PLGN_SIGNAL_CHLD };
	    PSP_putTypedMsgBuf(&msg, "signal", &sig, sizeof(sig));

	    sendMsg(&msg);
	}
	return true;
    } else {
	pluginflog("unable to signal forwarder\n");
    }
    return false;
}

void startGraceTime(Forwarder_Data_t *fw)
{
    if (!fw || fw->tid == -1 || !PSC_getPID(fw->tid)) return;

    PStask_t *fwTask = PStasklist_find(&managedTasks, fw->tid);
    if (!fwTask || fwTask->fd == -1 || !fwTask->sigChldCB) return;

    DDTypedMsg_t msg = {
	.header = {
	    .type = PSP_PF_MSG,
	    .dest = fw->tid,
	    .sender = PSC_getMyTID(),
	    .len = sizeof(msg) },
	.type = PLGN_START_GRACE };
    sendMsg(&msg);
}

void shutdownForwarder(Forwarder_Data_t *fw)
{
    if (!fw || fw->tid == -1 || !PSC_getPID(fw->tid)) return;

    PStask_t *fwTask = PStasklist_find(&managedTasks, fw->tid);
    if (!fwTask || fwTask->fd == -1) return;

    DDTypedMsg_t msg = {
	.header = {
	    .type = PSP_PF_MSG,
	    .dest = fw->tid,
	    .sender = PSC_getMyTID(),
	    .len = sizeof(msg) },
	.type = PLGN_SHUTDOWN };
    sendMsg(&msg);
}
