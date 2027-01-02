/*
 * token-odometer.c — Ultra-lightweight persistent LLM Token Odometer & Web UI
 *
 * Polls local llama-server Prometheus /metrics + /v1/models endpoints,
 * tracks all-time Grand Totals & Per-Model Totals (Prompt Ingested,
 * Prompt Cache Reused, Tokens Generated) across restarts and model swaps,
 * persists atomically to JSON, and serves a clean retro-modern "Tokens Served"
 * Web UI + /api/stats JSON endpoint.
 *
 * Build: gcc -O2 -march=x86-64-v3 -Wall -pthread -o token-odometer token-odometer.c
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define MAX_MODELS  64
#define MAX_TARGETS 16
#define NAME_LEN    128
#define HTTP_BUF    65536

typedef struct {
    char name[NAME_LEN];
    uint64_t prompt_tokens;
    uint64_t cached_tokens;
    uint64_t generated_tokens;
} ModelStat;

typedef struct {
    int port;
    int online;
    int busy;
    char model[NAME_LEN];
    double pp_tps;
    double tg_tps;
    uint64_t last_prompt;
    uint64_t last_cached;
    uint64_t last_gen;
    char last_model[NAME_LEN];
} TargetState;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile sig_atomic_t g_stop = 0;

static uint64_t g_total_prompt = 0;
static uint64_t g_total_cached = 0;
static uint64_t g_total_gen    = 0;
static uint64_t g_started_at   = 0;

static ModelStat g_models[MAX_MODELS];
static int g_model_count = 0;

static TargetState g_targets[MAX_TARGETS];
static int g_target_count = 0;

static int g_listen_port = 8090;
static char g_data_path[256] = "/models/etc/token_stats.json";
static int g_dirty = 0;

static void on_sig(int s) { (void)s; g_stop = 1; }

/* ---- Minimal HTTP GET to 127.0.0.1:<port><path> ---- */
static int http_get_local(int port, const char *path, char *out, size_t out_sz) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }

    char req[512];
    int rlen = snprintf(req, sizeof(req),
        "GET %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nConnection: close\r\n\r\n",
        path, port);
    if (send(fd, req, (size_t)rlen, 0) != rlen) {
        close(fd);
        return -1;
    }

    size_t total = 0;
    while (total + 1 < out_sz) {
        ssize_t n = recv(fd, out + total, out_sz - 1 - total, 0);
        if (n <= 0) break;
        total += (size_t)n;
    }
    out[total] = '\0';
    close(fd);

    char *body = strstr(out, "\r\n\r\n");
    if (!body) return -1;
    body += 4;
    size_t blen = strlen(body);
    memmove(out, body, blen + 1);
    return (int)blen;
}

static int parse_metric_u64(const char *text, const char *key, uint64_t *val) {
    size_t klen = strlen(key);
    const char *p = text;
    while ((p = strstr(p, key)) != NULL) {
        if ((p == text || p[-1] == '\n') && (p[klen] == ' ' || p[klen] == '\t')) {
            char *end = NULL;
            double d = strtod(p + klen, &end);
            if (end && end != p + klen && d >= 0.0) {
                *val = (uint64_t)(d + 0.5);
                return 0;
            }
        }
        p += klen;
    }
    return -1;
}

static int parse_metric_dbl(const char *text, const char *key, double *val) {
    size_t klen = strlen(key);
    const char *p = text;
    while ((p = strstr(p, key)) != NULL) {
        if ((p == text || p[-1] == '\n') && (p[klen] == ' ' || p[klen] == '\t')) {
            char *end = NULL;
            double d = strtod(p + klen, &end);
            if (end && end != p + klen) {
                *val = d;
                return 0;
            }
        }
        p += klen;
    }
    return -1;
}

static void clean_model_name(const char *raw, char *dst, size_t dst_sz) {
    const char *base = strrchr(raw, '/');
    const char *s = base ? base + 1 : raw;
    size_t i = 0;
    while (s[i] && i + 1 < dst_sz) {
        char c = s[i];
        if (c == '"' || c == '\\' || c < 0x20) break;
        dst[i++] = c;
    }
    dst[i] = '\0';
    size_t len = strlen(dst);
    if (len > 5 && strcmp(dst + len - 5, ".gguf") == 0) dst[len - 5] = '\0';
    if (dst[0] == '\0') snprintf(dst, dst_sz, "unknown-model");
}

static void parse_model_id_from_v1_models(const char *json, char *dst, size_t dst_sz) {
    const char *data = strstr(json, "\"data\"");
    const char *p = data ? strstr(data, "\"id\"") : strstr(json, "\"id\"");
    if (!p) { snprintf(dst, dst_sz, "unknown-model"); return; }
    p = strchr(p + 4, '"');
    if (!p) { snprintf(dst, dst_sz, "unknown-model"); return; }
    p++;
    char raw[256];
    size_t i = 0;
    while (p[i] && p[i] != '"' && i + 1 < sizeof(raw)) {
        raw[i] = p[i];
        i++;
    }
    raw[i] = '\0';
    clean_model_name(raw, dst, dst_sz);
}

static ModelStat *find_or_add_model(const char *name) {
    for (int i = 0; i < g_model_count; i++) {
        if (strcmp(g_models[i].name, name) == 0) return &g_models[i];
    }
    if (g_model_count < MAX_MODELS) {
        ModelStat *m = &g_models[g_model_count++];
        memset(m, 0, sizeof(*m));
        snprintf(m->name, sizeof(m->name), "%s", name);
        return m;
    }
    return &g_models[MAX_MODELS - 1];
}

/* ---- Atomic JSON persistence ---- */
static void save_state_locked(void) {
    char tmp_path[300];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g_data_path);
    FILE *f = fopen(tmp_path, "w");
    if (!f) return;

    fprintf(f, "{\n");
    fprintf(f, "  \"started_at\": %llu,\n", (unsigned long long)g_started_at);
    fprintf(f, "  \"updated_at\": %llu,\n", (unsigned long long)time(NULL));
    fprintf(f, "  \"totals\": {\n");
    fprintf(f, "    \"prompt_tokens\": %llu,\n", (unsigned long long)g_total_prompt);
    fprintf(f, "    \"cached_tokens\": %llu,\n", (unsigned long long)g_total_cached);
    fprintf(f, "    \"generated_tokens\": %llu\n", (unsigned long long)g_total_gen);
    fprintf(f, "  },\n");
    fprintf(f, "  \"models\": [\n");
    for (int i = 0; i < g_model_count; i++) {
        fprintf(f, "    {\"name\": \"%s\", \"prompt_tokens\": %llu, \"cached_tokens\": %llu, \"generated_tokens\": %llu}%s\n",
            g_models[i].name,
            (unsigned long long)g_models[i].prompt_tokens,
            (unsigned long long)g_models[i].cached_tokens,
            (unsigned long long)g_models[i].generated_tokens,
            (i + 1 < g_model_count) ? "," : "");
    }
    fprintf(f, "  ],\n");
    fprintf(f, "  \"checkpoints\": [\n");
    for (int i = 0; i < g_target_count; i++) {
        fprintf(f, "    {\"port\": %d, \"model\": \"%s\", \"last_prompt\": %llu, \"last_cached\": %llu, \"last_gen\": %llu}%s\n",
            g_targets[i].port,
            g_targets[i].last_model,
            (unsigned long long)g_targets[i].last_prompt,
            (unsigned long long)g_targets[i].last_cached,
            (unsigned long long)g_targets[i].last_gen,
            (i + 1 < g_target_count) ? "," : "");
    }
    fprintf(f, "  ]\n");
    fprintf(f, "}\n");
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    rename(tmp_path, g_data_path);
    g_dirty = 0;
}

static int extract_u64_field(const char *s, const char *key, uint64_t *out) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(s, pat);
    if (!p) return -1;
    p = strchr(p + strlen(pat), ':');
    if (!p) return -1;
    *out = strtoull(p + 1, NULL, 10);
    return 0;
}

static int extract_str_field(const char *s, const char *key, char *out, size_t out_sz) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(s, pat);
    if (!p) return -1;
    p = strchr(p + strlen(pat), ':');
    if (!p) return -1;
    p = strchr(p, '"');
    if (!p) return -1;
    p++;
    size_t i = 0;
    while (p[i] && p[i] != '"' && i + 1 < out_sz) { out[i] = p[i]; i++; }
    out[i] = '\0';
    return 0;
}

static void load_state(void) {
    FILE *f = fopen(g_data_path, "r");
    if (!f) {
        g_started_at = (uint64_t)time(NULL);
        return;
    }
    char *buf = calloc(1, HTTP_BUF);
    if (!buf) { fclose(f); return; }
    size_t n = fread(buf, 1, HTTP_BUF - 1, f);
    buf[n] = '\0';
    fclose(f);

    extract_u64_field(buf, "started_at", &g_started_at);
    if (!g_started_at) g_started_at = (uint64_t)time(NULL);

    const char *tot = strstr(buf, "\"totals\"");
    if (tot) {
        extract_u64_field(tot, "prompt_tokens", &g_total_prompt);
        extract_u64_field(tot, "cached_tokens", &g_total_cached);
        extract_u64_field(tot, "generated_tokens", &g_total_gen);
    }

    const char *mods = strstr(buf, "\"models\"");
    const char *chks = strstr(buf, "\"checkpoints\"");
    if (mods) {
        const char *p = mods;
        while ((p = strchr(p, '{')) != NULL && (!chks || p < chks)) {
            const char *e = strchr(p, '}');
            if (!e) break;
            char line[512];
            size_t len = (size_t)(e - p + 1);
            if (len >= sizeof(line)) len = sizeof(line) - 1;
            memcpy(line, p, len);
            line[len] = '\0';
            char name[NAME_LEN] = "";
            if (extract_str_field(line, "name", name, sizeof(name)) == 0 && name[0]) {
                ModelStat *m = find_or_add_model(name);
                extract_u64_field(line, "prompt_tokens", &m->prompt_tokens);
                extract_u64_field(line, "cached_tokens", &m->cached_tokens);
                extract_u64_field(line, "generated_tokens", &m->generated_tokens);
            }
            p = e + 1;
        }
    }

    if (chks) {
        const char *p = chks;
        while ((p = strchr(p, '{')) != NULL) {
            const char *e = strchr(p, '}');
            if (!e) break;
            char line[512];
            size_t len = (size_t)(e - p + 1);
            if (len >= sizeof(line)) len = sizeof(line) - 1;
            memcpy(line, p, len);
            line[len] = '\0';
            uint64_t port = 0;
            if (extract_u64_field(line, "port", &port) == 0) {
                for (int i = 0; i < g_target_count; i++) {
                    if (g_targets[i].port == (int)port) {
                        extract_str_field(line, "model", g_targets[i].last_model, sizeof(g_targets[i].last_model));
                        extract_u64_field(line, "last_prompt", &g_targets[i].last_prompt);
                        extract_u64_field(line, "last_cached", &g_targets[i].last_cached);
                        extract_u64_field(line, "last_gen", &g_targets[i].last_gen);
                    }
                }
            }
            p = e + 1;
        }
    }
    free(buf);
}

/* ---- Background poller thread ---- */
static void *poller_thread(void *arg) {
    (void)arg;
    char *mbuf = malloc(HTTP_BUF);
    char *jbuf = malloc(HTTP_BUF);
    time_t last_save = 0;

    while (!g_stop) {
        for (int i = 0; i < g_target_count; i++) {
            int port = g_targets[i].port;
            if (http_get_local(port, "/metrics", mbuf, HTTP_BUF) <= 0) {
                pthread_mutex_lock(&g_lock);
                g_targets[i].online = 0;
                g_targets[i].busy = 0;
                pthread_mutex_unlock(&g_lock);
                continue;
            }

            uint64_t cur_p = 0, cur_c = 0, cur_g = 0, busy = 0;
            double pp_tps = 0.0, tg_tps = 0.0;
            parse_metric_u64(mbuf, "llamacpp:prompt_tokens_total", &cur_p);
            parse_metric_u64(mbuf, "llamacpp:prompt_tokens_cached_total", &cur_c);
            parse_metric_u64(mbuf, "llamacpp:tokens_predicted_total", &cur_g);
            parse_metric_u64(mbuf, "llamacpp:requests_processing", &busy);
            parse_metric_dbl(mbuf, "llamacpp:prompt_tokens_seconds", &pp_tps);
            parse_metric_dbl(mbuf, "llamacpp:predicted_tokens_seconds", &tg_tps);

            char mname[NAME_LEN] = "unknown-model";
            if (http_get_local(port, "/v1/models", jbuf, HTTP_BUF) > 0) {
                parse_model_id_from_v1_models(jbuf, mname, sizeof(mname));
            }

            pthread_mutex_lock(&g_lock);
            TargetState *t = &g_targets[i];
            t->online = 1;
            t->busy = (int)(busy > 0);
            t->pp_tps = pp_tps;
            t->tg_tps = tg_tps;
            snprintf(t->model, sizeof(t->model), "%s", mname);

            int model_changed = (t->last_model[0] != '\0' && strcmp(t->last_model, mname) != 0);
            uint64_t dp = (model_changed || cur_p < t->last_prompt) ? cur_p : (cur_p - t->last_prompt);
            uint64_t dc = (model_changed || cur_c < t->last_cached) ? cur_c : (cur_c - t->last_cached);
            uint64_t dg = (model_changed || cur_g < t->last_gen)    ? cur_g : (cur_g - t->last_gen);

            if (dp || dc || dg || model_changed || t->last_model[0] == '\0') {
                g_total_prompt += dp;
                g_total_cached += dc;
                g_total_gen    += dg;
                ModelStat *m = find_or_add_model(mname);
                m->prompt_tokens    += dp;
                m->cached_tokens    += dc;
                m->generated_tokens += dg;
                t->last_prompt = cur_p;
                t->last_cached = cur_c;
                t->last_gen    = cur_g;
                snprintf(t->last_model, sizeof(t->last_model), "%s", mname);
                g_dirty = 1;
            }
            pthread_mutex_unlock(&g_lock);
        }

        time_t now = time(NULL);
        pthread_mutex_lock(&g_lock);
        if (g_dirty && (now - last_save >= 10)) {
            save_state_locked();
            last_save = now;
        }
        pthread_mutex_unlock(&g_lock);

        for (int s = 0; s < 3 && !g_stop; s++) sleep(1);
    }

    pthread_mutex_lock(&g_lock);
    if (g_dirty) save_state_locked();
    pthread_mutex_unlock(&g_lock);
    free(mbuf);
    free(jbuf);
    return NULL;
}

/* ---- Clean Retro-Modern "Tokens Served" Web Dashboard ---- */
static const char INDEX_HTML[] =
"<!DOCTYPE html><html lang='en'><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>LLM Token Odometer</title>"
"<style>"
":root{--bg:#0b0f17;--card:#131a26;--border:#233044;--text:#e6edf7;--muted:#8b9bb4;--gold:#fbbf24;--gold2:#f59e0b;--green:#34d399;--blue:#60a5fa;--purple:#c084fc;}"
"*{box-sizing:border-box;margin:0;padding:0;}"
"body{background:radial-gradient(circle at top,#162033 0%,var(--bg) 55%);color:var(--text);font-family:system-ui,-apple-system,Segoe UI,Roboto,sans-serif;min-height:100vh;padding:28px 18px;}"
".wrap{max-width:960px;margin:0 auto;}"
".sign{background:linear-gradient(145deg,#181f2e,#101520);border:2px solid rgba(251,191,36,.45);border-radius:20px;padding:34px 24px 28px;text-align:center;box-shadow:0 18px 50px rgba(0,0,0,.45),0 0 40px rgba(251,191,36,.08);margin-bottom:22px;position:relative;overflow:hidden;}"
".sign-tag{display:inline-block;font-size:12px;font-weight:700;letter-spacing:.22em;text-transform:uppercase;color:var(--gold);background:rgba(251,191,36,.1);border:1px solid rgba(251,191,36,.3);padding:5px 14px;border-radius:999px;margin-bottom:16px;}"
".odo{font-variant-numeric:tabular-nums;font-size:clamp(2.6rem,7vw,4.7rem);font-weight:900;letter-spacing:.04em;color:#fff;text-shadow:0 0 28px rgba(251,191,36,.35);line-height:1.05;margin:6px 0 10px;}"
".odo-sub{font-size:1.15rem;font-weight:700;letter-spacing:.18em;text-transform:uppercase;color:var(--gold);}"
".milestone{margin-top:14px;font-size:.9rem;color:var(--muted);}"
".milestone b{color:var(--text);}"
".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(220px,1fr));gap:14px;margin-bottom:22px;}"
".card{background:var(--card);border:1px solid var(--border);border-radius:14px;padding:18px 20px;}"
".card-lbl{font-size:.78rem;text-transform:uppercase;letter-spacing:.12em;color:var(--muted);margin-bottom:6px;}"
".card-val{font-size:1.85rem;font-weight:800;font-variant-numeric:tabular-nums;}"
".c-prompt{color:var(--blue);}.c-cache{color:var(--green);}.c-gen{color:var(--purple);}"
".card-note{font-size:.82rem;color:var(--muted);margin-top:4px;}"
".section-title{font-size:.82rem;font-weight:700;text-transform:uppercase;letter-spacing:.14em;color:var(--muted);margin:18px 0 10px 4px;}"
".live-row{display:flex;flex-wrap:wrap;gap:12px;margin-bottom:22px;}"
".pill{flex:1 1 260px;background:var(--card);border:1px solid var(--border);border-radius:12px;padding:14px 16px;display:flex;justify-content:space-between;align-items:center;gap:10px;}"
".dot{width:9px;height:9px;border-radius:50%;display:inline-block;margin-right:8px;}"
".dot.on{background:var(--green);box-shadow:0 0 10px var(--green);}.dot.busy{background:var(--gold);box-shadow:0 0 10px var(--gold);}.dot.off{background:#475569;}"
".pname{font-weight:700;font-size:.95rem;}.pspd{font-size:.8rem;color:var(--muted);font-variant-numeric:tabular-nums;margin-top:2px;}"
".pport{font-size:.78rem;color:var(--muted);background:#0d131f;border:1px solid var(--border);padding:3px 8px;border-radius:6px;font-family:monospace;}"
"table{width:100%;border-collapse:collapse;background:var(--card);border:1px solid var(--border);border-radius:14px;overflow:hidden;}"
"th,td{padding:13px 16px;text-align:right;border-bottom:1px solid var(--border);font-variant-numeric:tabular-nums;}"
"th:first-child,td:first-child{text-align:left;}"
"th{font-size:.75rem;text-transform:uppercase;letter-spacing:.1em;color:var(--muted);background:#101622;}"
"tr:last-child td{border-bottom:none;}td.mname{font-weight:700;color:#fff;}td.mtot{font-weight:800;color:var(--gold);}"
".foot{text-align:center;color:var(--muted);font-size:.78rem;margin-top:20px;}"
"</style></head><body><div class='wrap'>"
"<div class='sign'>"
"<div class='sign-tag'>Local LLM Appliance &bull; All-Time Odometer</div>"
"<div class='odo' id='grand'>0</div>"
"<div class='odo-sub'>Tokens Served</div>"
"<div class='milestone' id='mile'>Loading live counters...</div>"
"</div>"
"<div class='grid'>"
"<div class='card'><div class='card-lbl'>Prompt Ingested</div><div class='card-val c-prompt' id='t_prompt'>0</div><div class='card-note'>Fresh prompt tokens evaluated</div></div>"
"<div class='card'><div class='card-lbl'>Prompt Cache Reused</div><div class='card-val c-cache' id='t_cache'>0</div><div class='card-note' id='t_hit'>0% cache hit rate</div></div>"
"<div class='card'><div class='card-lbl'>Tokens Generated</div><div class='card-val c-gen' id='t_gen'>0</div><div class='card-note'>Assistant output tokens</div></div>"
"</div>"
"<div class='section-title'>Active Endpoints</div><div class='live-row' id='live'></div>"
"<div class='section-title'>Breakdown by Model</div>"
"<table><thead><tr><th>Model</th><th>Prompt Ingested</th><th>Cache Reused</th><th>Generated</th><th>Total Served</th><th>Share</th></tr></thead><tbody id='rows'></tbody></table>"
"<div class='foot'>Auto-refreshes every 3s &bull; Persisted to /models/etc/token_stats.json &bull; JSON API: <a href='/api/stats' style='color:#60a5fa;text-decoration:none;'>/api/stats</a></div>"
"</div><script>"
"const fmt=n=>Number(n||0).toLocaleString('en-US');"
"function milestoneText(t){if(t>=1e9)return'Over <b>'+(t/1e9).toFixed(2)+' Billion</b> tokens served!';if(t>=1e6)return'Over <b>'+(t/1e6).toFixed(2)+' Million</b> tokens served!';const pct=(t/1e6*100).toFixed(1);return'<b>'+pct+'%</b> of the way to <b>1,000,000</b> tokens served ('+fmt(1e6-t)+' to go)';}"
"async function tick(){try{const r=await fetch('/api/stats');const d=await r.json();const t=d.totals;const grand=t.prompt_tokens+t.cached_tokens+t.generated_tokens;"
"document.getElementById('grand').textContent=fmt(grand);"
"document.getElementById('mile').innerHTML=milestoneText(grand);"
"document.getElementById('t_prompt').textContent=fmt(t.prompt_tokens);"
"document.getElementById('t_cache').textContent=fmt(t.cached_tokens);"
"document.getElementById('t_gen').textContent=fmt(t.generated_tokens);"
"const pAll=t.prompt_tokens+t.cached_tokens;const hit=pAll>0?((t.cached_tokens/pAll)*100).toFixed(1):'0.0';"
"document.getElementById('t_hit').textContent=hit+'% prompt cache hit rate';"
"const live=document.getElementById('live');live.innerHTML=d.endpoints.filter(e=>e.online).map(e=>`<div class='pill'><div><div class='pname'><span class='dot ${e.busy?'busy':'on'}'></span>${e.model}</div><div class='pspd'>${e.busy?'Processing...':'Idle'} &bull; pp ${e.pp_tps.toFixed(1)} t/s &bull; tg ${e.tg_tps.toFixed(1)} t/s</div></div><span class='pport'>:${e.port}</span></div>`).join('')||'<div class=\"pill\"><div class=\"pspd\">No active llama-server endpoints detected</div></div>';"
"const mods=[...d.models].sort((a,b)=>(b.prompt_tokens+b.cached_tokens+b.generated_tokens)-(a.prompt_tokens+a.cached_tokens+a.generated_tokens));"
"document.getElementById('rows').innerHTML=mods.map(m=>{const mt=m.prompt_tokens+m.cached_tokens+m.generated_tokens;const sh=grand>0?(mt/grand*100).toFixed(1)+'%':'0%';return`<tr><td class='mname'>${m.name}</td><td>${fmt(m.prompt_tokens)}</td><td>${fmt(m.cached_tokens)}</td><td>${fmt(m.generated_tokens)}</td><td class='mtot'>${fmt(mt)}</td><td>${sh}</td></tr>`;}).join('');"
"}catch(e){}}"
"tick();setInterval(tick,3000);"
"</script></body></html>";

static void handle_client(int cfd) {
    char req[2048];
    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ssize_t n = recv(cfd, req, sizeof(req) - 1, 0);
    if (n <= 0) { close(cfd); return; }
    req[n] = '\0';

    char *resp = malloc(HTTP_BUF);
    if (!resp) { close(cfd); return; }

    if (strncmp(req, "GET /api/stats", 14) == 0) {
        char *body = malloc(HTTP_BUF - 512);
        if (!body) { free(resp); close(cfd); return; }
        pthread_mutex_lock(&g_lock);
        uint64_t grand = g_total_prompt + g_total_cached + g_total_gen;
        int pos = snprintf(body, HTTP_BUF - 512,
            "{\"started_at\":%llu,\"updated_at\":%llu,\"grand_total\":%llu,"
            "\"totals\":{\"prompt_tokens\":%llu,\"cached_tokens\":%llu,\"generated_tokens\":%llu},"
            "\"endpoints\":[",
            (unsigned long long)g_started_at,
            (unsigned long long)time(NULL),
            (unsigned long long)grand,
            (unsigned long long)g_total_prompt,
            (unsigned long long)g_total_cached,
            (unsigned long long)g_total_gen);
        for (int i = 0; i < g_target_count; i++) {
            pos += snprintf(body + pos, (size_t)(HTTP_BUF - 512 - pos),
                "%s{\"port\":%d,\"online\":%s,\"busy\":%s,\"model\":\"%s\",\"pp_tps\":%.2f,\"tg_tps\":%.2f}",
                i ? "," : "",
                g_targets[i].port,
                g_targets[i].online ? "true" : "false",
                g_targets[i].busy ? "true" : "false",
                g_targets[i].model,
                g_targets[i].pp_tps,
                g_targets[i].tg_tps);
        }
        pos += snprintf(body + pos, (size_t)(HTTP_BUF - 512 - pos), "],\"models\":[");
        for (int i = 0; i < g_model_count; i++) {
            pos += snprintf(body + pos, (size_t)(HTTP_BUF - 512 - pos),
                "%s{\"name\":\"%s\",\"prompt_tokens\":%llu,\"cached_tokens\":%llu,\"generated_tokens\":%llu}",
                i ? "," : "",
                g_models[i].name,
                (unsigned long long)g_models[i].prompt_tokens,
                (unsigned long long)g_models[i].cached_tokens,
                (unsigned long long)g_models[i].generated_tokens);
        }
        pos += snprintf(body + pos, (size_t)(HTTP_BUF - 512 - pos), "]}");
        pthread_mutex_unlock(&g_lock);

        int hlen = snprintf(resp, HTTP_BUF,
            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nAccess-Control-Allow-Origin: *\r\n"
            "Cache-Control: no-store\r\nContent-Length: %d\r\nConnection: close\r\n\r\n", pos);
        send(cfd, resp, (size_t)hlen, 0);
        send(cfd, body, (size_t)pos, 0);
        free(body);
    } else {
        size_t blen = strlen(INDEX_HTML);
        int hlen = snprintf(resp, HTTP_BUF,
            "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
            "Cache-Control: no-cache\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", blen);
        send(cfd, resp, (size_t)hlen, 0);
        send(cfd, INDEX_HTML, blen, 0);
    }

    free(resp);
    close(cfd);
}

int main(int argc, char **argv) {
    const char *targets_arg = "8080,8081,8082,8083";
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            g_listen_port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--data") == 0 && i + 1 < argc) {
            snprintf(g_data_path, sizeof(g_data_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--targets") == 0 && i + 1 < argc) {
            targets_arg = argv[++i];
        }
    }

    char tcopy[256];
    snprintf(tcopy, sizeof(tcopy), "%s", targets_arg);
    char *tok = strtok(tcopy, ",");
    while (tok && g_target_count < MAX_TARGETS) {
        int p = atoi(tok);
        if (p > 0) {
            memset(&g_targets[g_target_count], 0, sizeof(TargetState));
            g_targets[g_target_count].port = p;
            snprintf(g_targets[g_target_count].model, NAME_LEN, "offline");
            g_target_count++;
        }
        tok = strtok(NULL, ",");
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    load_state();

    pthread_t th;
    pthread_create(&th, NULL, poller_thread, NULL);

    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)g_listen_port);

    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(sfd, 16) < 0) {
        perror("bind/listen");
        return 1;
    }

    fprintf(stderr, "token-odometer listening on :%d (data=%s, targets=%s)\n",
        g_listen_port, g_data_path, targets_arg);

    while (!g_stop) {
        struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sfd, &rfds);
        if (select(sfd + 1, &rfds, NULL, NULL, &tv) > 0) {
            int cfd = accept(sfd, NULL, NULL);
            if (cfd >= 0) handle_client(cfd);
        }
    }

    close(sfd);
    pthread_join(th, NULL);
    return 0;
}
