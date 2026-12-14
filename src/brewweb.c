/*
 * brewweb - tiny HTTP/1.0 dashboard server (port 8080 by default).
 * Static page is compiled in (web_index.h). JSON API:
 *
 *   GET  /api/status                      controller + safety state
 *   POST /api/start   dose=&ratio=&temp=&grind=&bloom=&bloom_s=&pours=&flow=&pause=
 *   POST /api/stop
 *   POST /api/feedback taste=sour&score=3 coach advice
 *   POST /api/fault   kind=kill|hang|overheat|sensor
 *   POST /api/reset                       clear latched e-stop
 *
 * Runs at normal priority. QNX message passing lends it the right
 * priority only for the duration of each request to the controller.
 *
 * Copyright (c) 2026 FRONTIERA SpA. Licensed under the Apache License 2.0.
 */
#include <errno.h>
#include <arpa/inet.h>   /* htons/htonl (portable home on QNX io-sock and POSIX) */
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "backend.h"
#include "web_index.h"

/* ------------------------------------------------------------ buffer */
typedef struct { char *p; size_t n, cap; } sbuf_t;

static void sb_printf(sbuf_t *b, const char *fmt, ...)
{
    for (;;) {
        va_list ap;
        va_start(ap, fmt);
        int w = vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap);
        va_end(ap);
        if (w < 0) return;
        if (b->n + (size_t)w < b->cap) { b->n += (size_t)w; return; }
        size_t nc = (b->cap ? b->cap * 2 : 4096) + (size_t)w;
        char *np = realloc(b->p, nc);
        if (!np) return;
        b->p = np; b->cap = nc;
    }
}

static void sb_str(sbuf_t *b, const char *s)   /* JSON string escape */
{
    sb_printf(b, "\"");
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') sb_printf(b, "\\%c", c);
        else if (c < 0x20) sb_printf(b, "\\u%04x", c);
        else sb_printf(b, "%c", c);
    }
    sb_printf(b, "\"");
}

static const char *find_ci(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    for (; *hay; hay++)
        if (strncasecmp(hay, needle, n) == 0) return hay;
    return NULL;
}

/* ------------------------------------------------------------ params */
static int param(const char *body, const char *key, char *out, size_t len)
{
    size_t kl = strlen(key);
    const char *p = body;
    while (p && *p) {
        if (strncmp(p, key, kl) == 0 && p[kl] == '=') {
            p += kl + 1;
            size_t i = 0;
            while (*p && *p != '&' && i + 1 < len) {
                if (*p == '+') out[i++] = ' ';
                else if (*p == '%' && p[1] && p[2]) { char h[3] = { p[1], p[2], 0 }; out[i++] = (char)strtol(h, NULL, 16); p += 2; }
                else out[i++] = *p;
                p++;
            }
            out[i] = 0;
            return 1;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return 0;
}

static double param_d(const char *body, const char *key, double def)
{
    char v[32];
    return param(body, key, v, sizeof(v)) ? atof(v) : def;
}

/* -------------------------------------------------------------- json */
static void json_recipe(sbuf_t *b, const brew_recipe_t *r)
{
    sb_printf(b, "{\"dose\":%.1f,\"ratio\":%.2f,\"temp\":%.1f,\"grind\":%.0f,\"bloom\":%.2f,"
                 "\"bloom_s\":%.0f,\"pours\":%d,\"flow\":%.1f,\"pause\":%.0f,\"water\":%.1f}",
              r->dose_g, r->ratio, r->temp_c, r->grind_um, r->bloom_ratio, r->bloom_s,
              r->pours, r->pour_flow_gs, r->pause_s, brew_recipe_water_g(r));
}

static void api_status(sbuf_t *b)
{
    brew_status_t s;
    brew_safety_status_t f;
    int ok = be_status(&s) == 0;
    int fok = be_safety(&f) == 0;
    sb_printf(b, "{\"platform\":");
    sb_str(b, be_platform());
    sb_printf(b, ",\"controller\":%s", ok ? "true" : "false");
    if (ok) {
        sb_printf(b, ",\"pid\":%d,\"state\":", s.pid);
        sb_str(b, brew_state_name((brew_state_t)s.state));
        sb_printf(b, ",\"pour\":%d,\"restarts\":%d,\"recipe\":", s.pour_idx, s.restarts_seen);
        json_recipe(b, &s.recipe);
        sb_printf(b, ",\"temp\":%.2f,\"setpoint\":%.1f,\"kettle_g\":%.1f,\"heater\":%.3f,"
                     "\"pump\":%.3f,\"flow\":%.2f,\"flow_target\":%.2f,\"scale\":%.2f,\"cup\":%.2f,"
                     "\"target\":%.1f,\"brew_t\":%.1f,\"ey\":%.2f,\"tds\":%.3f,\"estop\":%u,\"faults\":%u,"
                     "\"t\":%.3f,\"coach_n\":%d",
                  s.hw.temp_c, s.setpoint_c, s.hw.kettle_water_g, s.hw.heater_duty, s.hw.pump_duty,
                  s.flow_meas_gs, s.flow_target_gs, s.hw.scale_g, s.hw.cup_g, s.target_g, s.brew_t,
                  s.hw.sim_ey_pct, s.hw.sim_tds_pct, s.hw.estop, s.hw.faults, s.hw.sim_time_s, s.coach_n);
        sb_printf(b, ",\"rt\":{\"ticks\":%llu,\"last_us\":%.1f,\"avg_us\":%.1f,\"max_us\":%.1f,"
                     "\"exec_max_us\":%.1f,\"overruns\":%llu}",
                  (unsigned long long)s.rt.ticks, s.rt.last_us, s.rt.avg_us, s.rt.max_us,
                  s.rt.exec_max_us, (unsigned long long)s.rt.overruns);
        if (s.have_result)
            sb_printf(b, ",\"result\":{\"ey\":%.2f,\"tds\":%.3f,\"time\":%.0f,\"predicted\":\"%s\"}",
                      s.result.ey_pct, s.result.tds_pct, s.result.time_s, brew_taste_name(s.result.predicted));
    }
    sb_printf(b, ",\"safety\":");
    if (fok) {
        sb_printf(b, "{\"armed\":%d,\"estop\":%d,\"ctl_pid\":%d,\"alive\":%d,\"hb_age_ms\":%.1f,"
                     "\"limit\":%.1f,\"trips\":%u,\"kills\":%u,\"events\":[",
                  f.armed, f.estop, f.ctl_pid, f.ctl_alive, f.hb_age_ms, f.limit_c, f.trips, f.kills);
        int first = 1;
        for (int i = 0; i < BREW_EVENTS; i++) {
            if (!f.events[i][0]) continue;
            if (!first) sb_printf(b, ",");
            sb_str(b, f.events[i]);
            first = 0;
        }
        sb_printf(b, "]}");
    } else {
        sb_printf(b, "null");
    }
    sb_printf(b, "}");
}

static void api_start(sbuf_t *b, const char *body)
{
    brew_recipe_t r;
    brew_recipe_default(&r);
    r.dose_g       = param_d(body, "dose", r.dose_g);
    r.ratio        = param_d(body, "ratio", r.ratio);
    r.temp_c       = param_d(body, "temp", r.temp_c);
    r.grind_um     = param_d(body, "grind", r.grind_um);
    r.bloom_ratio  = param_d(body, "bloom", r.bloom_ratio);
    r.bloom_s      = param_d(body, "bloom_s", r.bloom_s);
    r.pours        = (int)param_d(body, "pours", r.pours);
    r.pour_flow_gs = param_d(body, "flow", r.pour_flow_gs);
    r.pause_s      = param_d(body, "pause", r.pause_s);
    brew_reply_t rep = { 0, "controller not reachable" };
    be_start(&r, &rep);
    sb_printf(b, "{\"ok\":%s,\"message\":", rep.ok ? "true" : "false");
    sb_str(b, rep.ok ? "brew started" : rep.why);
    sb_printf(b, "}");
}

static void api_feedback(sbuf_t *b, const char *body)
{
    char t[16] = "balanced";
    param(body, "taste", t, sizeof(t));
    brew_taste_t taste;
    if (!brew_taste_parse(t, &taste)) { sb_printf(b, "{\"ok\":false,\"message\":\"unknown taste\"}"); return; }
    int score = (int)param_d(body, "score", 3);
    if (score < 1) score = 1;
    if (score > 5) score = 5;
    brew_advice_t a;
    if (be_feedback(taste, score, &a) != 0) { sb_printf(b, "{\"ok\":false,\"message\":\"controller not reachable\"}"); return; }
    sb_printf(b, "{\"ok\":true,\"advice\":");
    sb_str(b, a.advice);
    sb_printf(b, ",\"expected\":%.2f,\"uncertainty\":%.2f,\"next\":", a.expected_score, a.uncertainty);
    json_recipe(b, &a.next);
    sb_printf(b, "}");
}

static void api_msg(sbuf_t *b, int ok, const char *m)
{
    sb_printf(b, "{\"ok\":%s,\"message\":", ok ? "true" : "false");
    sb_str(b, m);
    sb_printf(b, "}");
}

/* -------------------------------------------------------------- http */
static void reply(int fd, int code, const char *ctype, const char *body, size_t len)
{
    char hdr[256];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.0 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
                     code, code == 200 ? "OK" : (code == 404 ? "Not Found" : "Bad Request"), ctype, len);
    if (write(fd, hdr, (size_t)n) < 0) return;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, body + off, len - off);
        if (w <= 0) return;
        off += (size_t)w;
    }
}

static void handle(int fd)
{
    char req[8192];
    size_t got = 0;
    char *hdr_end = NULL;
    while (got + 1 < sizeof(req)) {
        ssize_t r = read(fd, req + got, sizeof(req) - 1 - got);
        if (r <= 0) break;
        got += (size_t)r;
        req[got] = 0;
        hdr_end = strstr(req, "\r\n\r\n");
        if (hdr_end) {
            const char *cl = find_ci(req, "Content-Length:");
            size_t need = cl ? (size_t)atoi(cl + 15) : 0;
            size_t have = got - (size_t)(hdr_end + 4 - req);
            if (have >= need) break;
        }
    }
    req[got] = 0;
    if (!hdr_end) return;

    char method[8] = "", path[256] = "";
    sscanf(req, "%7s %255s", method, path);
    const char *body = hdr_end + 4;
    char *q = strchr(path, '?');
    if (q) { *q = 0; if (!*body) body = q + 1; }

    sbuf_t b = { 0 };
    char msg[128];
    if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
        reply(fd, 200, "text/html; charset=utf-8", (const char *)web_index_html, web_index_html_len);
        return;
    } else if (!strcmp(path, "/api/status")) {
        api_status(&b);
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/start")) {
        api_start(&b, body);
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/stop")) {
        api_msg(&b, be_stop() == 0, "stopped");
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/feedback")) {
        api_feedback(&b, body);
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/fault")) {
        char kind[16] = "";
        param(body, "kind", kind, sizeof(kind));
        int r = be_fault(kind, msg, sizeof(msg));
        api_msg(&b, r == 0, msg);
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/reset")) {
        int r = be_reset(msg, sizeof(msg));
        api_msg(&b, r == 0, msg);
    } else {
        reply(fd, 404, "text/plain", "not found\n", 10);
        return;
    }
    reply(fd, 200, "application/json", b.p ? b.p : "{}", b.p ? b.n : 2);
    free(b.p);
}

int main(int argc, char **argv)
{
    int port = argc > 1 ? atoi(argv[1]) : 8080;
    signal(SIGPIPE, SIG_IGN);
    if (be_init() != 0) { fprintf(stderr, "brewweb: backend init failed\n"); return 1; }

    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == -1) {   /* e.g. io-sock not up yet: exit, brewsup restarts us */
        perror("brewweb: socket");
        return 1;
    }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) == -1 || listen(s, 16) == -1) {
        perror("brewweb: bind/listen");
        return 1;
    }
    printf("brewweb: dashboard on http://0.0.0.0:%d (%s)\n", port, be_platform());
    fflush(stdout);
    for (;;) {
        int c = accept(s, NULL, NULL);
        if (c == -1) { if (errno == EINTR) continue; continue; }
        struct timeval tv = { 2, 0 };
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        handle(c);
        close(c);
    }
}
