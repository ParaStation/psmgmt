/*
 * ParaStation
 *
 * Copyright (C) 2003-2004 ParTec AG, Karlsruhe
 * Copyright (C) 2005-2021 ParTec Cluster Competence Center GmbH, Munich
 * Copyright (C) 2021-2026 ParTec AG, Munich
 *
 * This file may be distributed under the terms of the Q Public License
 * as defined in the file LICENSE.QPL included in the packaging of this
 * file.
 */
#include "psdaemonprotocol.h"

#include <stdio.h>
#include <string.h>

#include "pspluginprotocol.h"

#define typeName(type) { type, #type }

/*
 * string identification of message IDs.
 * Nicer output for errors and debugging.
 */
typedef struct {
    int id;
    char *name;
} msgString_t;

static msgString_t daemonMessages[] = {
    typeName(PSP_DD_DAEMONCONNECT),
    typeName(PSP_DD_DAEMONESTABLISHED),
    typeName(PSP_DD_DAEMONSHUTDOWN),

    typeName(PSP_DD_SENDSTOP),
    typeName(PSP_DD_SENDCONT),
    typeName(PSP_DD_SENDSTOPACK),

    typeName(PSP_DD_CHILDDEAD),
    typeName(PSP_DD_CHILDBORN),
    typeName(PSP_DD_CHILDACK),
    typeName(PSP_DD_CHILDRESREL),

    typeName(PSP_DD_NEWANCESTOR),
    typeName(PSP_DD_ADOPTCHILDSET),
    typeName(PSP_DD_ADOPTFAILED),
    typeName(PSP_DD_INHERITDONE),
    typeName(PSP_DD_INHERITFAILED),

    typeName(PSP_DD_CREATEPART),
    typeName(PSP_DD_PROVIDEPART),
    typeName(PSP_DD_GETTASKS),
    typeName(PSP_DD_PROVIDETASK),
    typeName(PSP_DD_CANCELPART),
    typeName(PSP_DD_TASKDEAD),
    typeName(PSP_DD_TASKSUSPEND),
    typeName(PSP_DD_TASKRESUME),

    typeName(PSP_DD_LOAD),
    typeName(PSP_DD_ACTIVE_NODES),
    typeName(PSP_DD_DEAD_NODE),
    typeName(PSP_DD_MASTER_IS),

    typeName(PSP_DD_REGISTERPART),
    typeName(PSP_DD_GETRESERVATION),
    typeName(PSP_DD_GETSLOTS),
    typeName(PSP_DD_SLOTSRES),
    typeName(PSP_DD_RESERVATIONRES),

    typeName(PSP_DD_RESCREATED),
    typeName(PSP_DD_RESRELEASED),
    typeName(PSP_DD_RESSLOTS),
    typeName(PSP_DD_RESCLEANUP),
    typeName(PSP_DD_RESFINALIZED),
    typeName(PSP_DD_JOBCOMPLETE),

    {0, NULL }
};

static msgString_t pluginMessages[] = {
    typeName(PSP_PLUG_ACCOUNT),
    typeName(PSP_PLUG_PELOGUE),
    typeName(PSP_PLUG_PSSLURM),
    typeName(PSP_PLUG_PSEXEC),
    typeName(PSP_PLUG_PSPMIX),
    typeName(PSP_PLUG_PSGW),
    typeName(PSP_PLUG_NODEINFO),
    typeName(PSP_PLUG_RRCOMM),
    {0, NULL }
};

static char *printPluginMsg(int msgtype)
{
    for (int m = 0; pluginMessages[m].name; m++) {
	if (pluginMessages[m].id == msgtype) return pluginMessages[m].name;
    }

    static char txt[30];
    snprintf(txt, sizeof(txt), "msgtype %#x UNKNOWN", msgtype);
    return txt;
}

char *PSDaemonP_printMsg(int msgtype)
{
    if (msgtype < 0x0100) {
	return PSP_printMsg(msgtype);
    } else if (msgtype >= 0x0200) {
	return printPluginMsg(msgtype);
    }

    for (int m = 0; daemonMessages[m].name; m++) {
	if (daemonMessages[m].id == msgtype) return daemonMessages[m].name;
    }

    static char txt[30];
    snprintf(txt, sizeof(txt), "msgtype %#x UNKNOWN", msgtype);
    return txt;
}

static int16_t resolvePluginType(char *typeStr)
{
    if (!typeStr) return -1;

    for (int m = 0; pluginMessages[m].name; m++) {
	if (!strcmp(pluginMessages[m].name, typeStr)) {
	    return pluginMessages[m].id;
	}
    }

    return -1;
}

int16_t PSDaemonP_resolveType(char *typeStr)
{
    if (!typeStr) return -1;

    int16_t type = PSP_resolveType(typeStr);
    if (type > -1) return type;

    type = resolvePluginType(typeStr);
    if (type > -1) return type;

    for (int m = 0; daemonMessages[m].name; m++) {
	if (!strcmp(daemonMessages[m].name, typeStr)) {
	    return daemonMessages[m].id;
	}
    }

    return -1;
}
