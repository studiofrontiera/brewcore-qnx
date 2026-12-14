/*
 * Dashboard backend over QNX message passing.
 * Copyright (c) 2026 FRONTIERA SpA. Licensed under the Apache License 2.0.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/neutrino.h>
#include <sys/dispatch.h>
#include <sys/utsname.h>

#include "backend.h"

static int ctl_coid = -1, safety_coid = -1;

/* named brew_send, not send(): avoids clashing with the BSD socket send()
 * prototype if any QNX header pulls in <sys/socket.h> */
static int brew_send(int *coid, const char *name, const void *smsg, size_t slen, void *rmsg, size_t rlen)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        if (*coid == -1) *coid = name_open(name, 0);
        if (*coid == -1) return -1;
        if (MsgSend(*coid, smsg, slen, rmsg, rlen) != -1) return 0;
        if (errno != EBADF && errno != ESRCH && errno != ENOTCONN) return -1; /* server said no */
        /* server restarted: reconnect once */
        name_close(*coid);
        *coid = -1;
    }
    return -1;
}

static int simple(uint16_t type)
{
    brew_msg_hdr_t h = { type, 0, 0 };
    return brew_send(&ctl_coid, BREW_CTL_NAME, &h, sizeof(h), NULL, 0);
}

int be_init(void) { return 0; }

int be_status(brew_status_t *s)
{
    brew_msg_hdr_t h = { BREW_MSG_STATUS, 0, 0 };
    return brew_send(&ctl_coid, BREW_CTL_NAME, &h, sizeof(h), s, sizeof(*s));
}

int be_safety(brew_safety_status_t *s)
{
    brew_msg_hdr_t h = { BREW_MSG_SAFETY_STATUS, 0, 0 };
    return brew_send(&safety_coid, BREW_SAFETY_NAME, &h, sizeof(h), s, sizeof(*s));
}

int be_start(const brew_recipe_t *r, brew_reply_t *rep)
{
    brew_msg_start_t m = { { BREW_MSG_START, 0, 0 }, *r };
    return brew_send(&ctl_coid, BREW_CTL_NAME, &m, sizeof(m), rep, sizeof(*rep));
}

int be_stop(void) { return simple(BREW_MSG_STOP); }

int be_feedback(int taste, int score, brew_advice_t *adv)
{
    brew_msg_feedback_t m = { { BREW_MSG_FEEDBACK, 0, 0 }, taste, score };
    return brew_send(&ctl_coid, BREW_CTL_NAME, &m, sizeof(m), adv, sizeof(*adv));
}

int be_fault(const char *kind, char *msg, size_t len)
{
    if (strcmp(kind, "kill") == 0) {
        brew_status_t s;
        if (be_status(&s) != 0) { snprintf(msg, len, "controller not reachable"); return -1; }
        kill(s.pid, SIGKILL);
        snprintf(msg, len, "SIGKILL sent to brewctl pid %d", s.pid);
        return 0;
    }
    if (strcmp(kind, "hang") == 0) {
        int r = simple(BREW_MSG_HANG);
        snprintf(msg, len, "controller loop stalled");
        return r;
    }
    uint32_t mask = 0;
    if (strcmp(kind, "overheat") == 0) mask = BREW_FAULT_HEATER_STUCK;
    else if (strcmp(kind, "sensor") == 0) mask = BREW_FAULT_SENSOR_FREEZE;
    else { snprintf(msg, len, "unknown fault"); return -1; }
    brew_msg_u32_t m = { { BREW_MSG_FAULT, 0, 0 }, mask };
    int r = brew_send(&ctl_coid, BREW_CTL_NAME, &m, sizeof(m), NULL, 0);
    snprintf(msg, len, mask == BREW_FAULT_HEATER_STUCK ? "heater relay welded ON" : "thermistor frozen");
    return r;
}

int be_reset(char *msg, size_t len)
{
    brew_msg_hdr_t h = { BREW_MSG_SAFETY_RESET, 0, 0 };
    if (brew_send(&safety_coid, BREW_SAFETY_NAME, &h, sizeof(h), NULL, 0) != 0) {
        snprintf(msg, len, errno == EBUSY ? "kettle still too hot to reset" : "safety not reachable");
        return -1;
    }
    snprintf(msg, len, "e-stop cleared");
    return 0;
}

const char *be_platform(void)
{
    static char buf[128];
    struct utsname u;
    if (uname(&u) == 0) snprintf(buf, sizeof(buf), "%s %s %s", u.sysname, u.release, u.machine);
    else snprintf(buf, sizeof(buf), "QNX");
    return buf;
}
