/*
 * Dashboard backend interface. On QNX it is QNX message passing to
 * brewctl / brewsafety (backend_qnx.c). On a development host it is an
 * in-process simulation (backend_host.c) so the UI can be worked on
 * without a target.
 *
 * Copyright (c) 2026 FRONTIERA SpA. Licensed under the Apache License 2.0.
 */
#ifndef BACKEND_H
#define BACKEND_H

#include <stddef.h>
#include "brewipc.h"

int  be_init(void);
int  be_status(brew_status_t *s);
int  be_safety(brew_safety_status_t *s);
int  be_start(const brew_recipe_t *r, brew_reply_t *rep);
int  be_stop(void);
int  be_feedback(int taste, int score, brew_advice_t *adv);
int  be_fault(const char *kind, char *msg, size_t len);   /* kill|hang|overheat|sensor */
int  be_reset(char *msg, size_t len);
const char *be_platform(void);

#endif
