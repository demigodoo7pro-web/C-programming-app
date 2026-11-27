/*
 * SmartWatt - Household Electricity Consumption Monitoring and Analysis
 * Single-file C web application (POSIX sockets, no external libraries).
 *
 * Build : gcc -O2 -Wall -o smartwatt smartwatt.c -lm
 * Run   : ./smartwatt [port]        (default 8080, then open http://localhost:8080)
 * Test  : ./smartwatt --test        (runs built-in self tests, no server)
 *
 * Modules (as in the project plan)
 *   1. Data & Appliance Management : struct Appliance, validation, CSV storage, REST API
 *   2. Calculation & Billing       : kWh maths, slab tariff, summary, suggestions
 *   3. Web Interface & Analysis    : embedded HTML/JS dashboard + printable report
 *
 * Data files (created beside the executable's working directory):
 *   appliances.csv  id,name,room,watts,hours,qty
 *   tariff.csv      "slab,<upper_limit_units>,<rate_per_unit>" lines (limit 0 = no upper
 *                   limit) and an optional "fixed,<amount>" line. Edit freely.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <stdarg.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* ======================= Module 1: data & storage ======================= */
#define MAX_APPS   200
#define MAX_SLABS  16
#define APP_FILE   "appliances.csv"
#define TARIFF_FILE "tariff.csv"

struct Appliance {
    int   id;
    char  name[30];
    char  room[20];
    float watts;
    float hours_per_day;
    int   quantity;
};

static struct Appliance apps[MAX_APPS];
static int n_apps = 0, next_id = 1;

struct Slab { double upto; double rate; };      /* upto <= 0 means unlimited */
static struct Slab slabs[MAX_SLABS];
static int n_slabs = 0;
static double fixed_charge = 0.0;

/* Strip characters that would break CSV/JSON; trim; return length. */
static void clean_text(char *dst, size_t cap, const char *src)
{
    size_t j = 0;
    while (*src && isspace((unsigned char)*src)) src++;
    for (; *src && j + 1 < cap; src++) {
        unsigned char c = (unsigned char)*src;
        dst[j++] = (c < 32 || c == ',' || c == '"' || c == '\\' || c == '<' || c == '>') ? ' ' : (char)c;
    }
    while (j > 0 && dst[j - 1] == ' ') j--;
    dst[j] = 0;
}

/* Validate a candidate record. Returns 1 if OK, else 0 and fills err. */
static int validate(const struct Appliance *a, char *err, size_t cap)
{
    if (a->name[0] == 0)                         { snprintf(err, cap, "Name is required"); return 0; }
    if (a->room[0] == 0)                         { snprintf(err, cap, "Room is required"); return 0; }
    if (!(a->watts > 0) || a->watts > 10000)     { snprintf(err, cap, "Wattage must be between 0 and 10000"); return 0; }
    if (!(a->hours_per_day >= 0) || a->hours_per_day > 24) { snprintf(err, cap, "Hours per day must be between 0 and 24"); return 0; }
    if (a->quantity < 1 || a->quantity > 1000)   { snprintf(err, cap, "Quantity must be between 1 and 1000"); return 0; }
    return 1;
}

static void save_apps(void)
{
    FILE *f = fopen(APP_FILE ".tmp", "w");
    if (!f) { perror("save"); return; }
    for (int i = 0; i < n_apps; i++)
        fprintf(f, "%d,%s,%s,%g,%g,%d\n", apps[i].id, apps[i].name, apps[i].room,
                apps[i].watts, apps[i].hours_per_day, apps[i].quantity);
    fclose(f);
    rename(APP_FILE ".tmp", APP_FILE);
}

static void load_apps(void)
{
    FILE *f = fopen(APP_FILE, "r");
    char line[256];
    n_apps = 0; next_id = 1;
    if (!f) return;
    while (fgets(line, sizeof line, f) && n_apps < MAX_APPS) {
        struct Appliance a; char err[80]; char *p = line, *fld[6]; int k = 0;
        memset(&a, 0, sizeof a);
        line[strcspn(line, "\r\n")] = 0;
        while (k < 6) { fld[k++] = p; p = strchr(p, ','); if (!p) break; *p++ = 0; }
        if (k != 6) continue;
        a.id = atoi(fld[0]);
        clean_text(a.name, sizeof a.name, fld[1]);
        clean_text(a.room, sizeof a.room, fld[2]);
        a.watts = (float)atof(fld[3]); a.hours_per_day = (float)atof(fld[4]); a.quantity = atoi(fld[5]);
        if (a.id > 0 && validate(&a, err, sizeof err)) {
            apps[n_apps++] = a;
            if (a.id >= next_id) next_id = a.id + 1;
        }
    }
    fclose(f);
}

static int find_idx(int id)
{
    for (int i = 0; i < n_apps; i++) if (apps[i].id == id) return i;
    return -1;
}

/* ===================== Module 2: calculation & billing ===================== */
static void default_tariff(void)
{
    /* Sample domestic slabs (cumulative upper limits). Replace via tariff.csv. */
    static const struct Slab d[] = {{100,0.0},{200,2.35},{400,4.70},{500,6.30},
                                    {600,8.40},{800,9.45},{1000,10.50},{0,11.55}};
    n_slabs = (int)(sizeof d / sizeof d[0]);
    memcpy(slabs, d, sizeof d);
    fixed_charge = 0.0;
}

static void load_tariff(void)
{
    FILE *f = fopen(TARIFF_FILE, "r");
    char line[128];
    if (!f) {
        default_tariff();
        f = fopen(TARIFF_FILE, "w");
        if (f) {
            fprintf(f, "# slab,<upper limit in units (0 = no limit)>,<rate per unit>\n");
            for (int i = 0; i < n_slabs; i++) fprintf(f, "slab,%g,%g\n", slabs[i].upto, slabs[i].rate);
            fprintf(f, "fixed,%g\n", fixed_charge);
            fclose(f);
        }
        return;
    }
    n_slabs = 0; fixed_charge = 0;
    while (fgets(line, sizeof line, f)) {
        double a, b;
        if (sscanf(line, "slab,%lf,%lf", &a, &b) == 2 && n_slabs < MAX_SLABS && b >= 0)
            slabs[n_slabs].upto = a, slabs[n_slabs++].rate = b;
        else if (sscanf(line, "fixed,%lf", &a) == 1 && a >= 0) fixed_charge = a;
    }
    fclose(f);
    if (n_slabs == 0) default_tariff();
}

static double kwh_per_day(const struct Appliance *a)
{
    return (double)a->watts * a->hours_per_day * a->quantity / 1000.0;
}

struct BillLine { double from, to, units, rate, amount; };
struct Bill { struct BillLine line[MAX_SLABS]; int n; double energy, fixed, total; };

/* Slab billing: each unit is charged at the rate of the slab it falls in. */
static void compute_bill(double units, struct Bill *b)
{
    double prev = 0;
    memset(b, 0, sizeof *b);
    for (int i = 0; i < n_slabs && units > prev; i++) {
        double top = (slabs[i].upto > 0) ? slabs[i].upto : 1e18;
        double used = (units < top ? units : top) - prev;
        if (used > 0) {
            struct BillLine *l = &b->line[b->n++];
            l->from = prev; l->to = slabs[i].upto > 0 ? slabs[i].upto : -1;
            l->units = used; l->rate = slabs[i].rate; l->amount = used * slabs[i].rate;
            b->energy += l->amount;
        }
        prev = top;
    }
    b->fixed = fixed_charge;
    b->total = b->energy + b->fixed;
}

static int days_in_month(int year, int month0)
{
    static const int d[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    int leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    return d[month0] + (month0 == 1 && leap);
}

/* ============================ small string buffer ============================ */
struct Buf { char *p; size_t len, cap; };

static void bprintf(struct Buf *b, const char *fmt, ...)
{
    va_list ap; int n;
    for (;;) {
        va_start(ap, fmt);
        n = vsnprintf(b->p ? b->p + b->len : NULL, b->cap - b->len, fmt, ap);
        va_end(ap);
        if (n >= 0 && b->p && (size_t)n < b->cap - b->len) { b->len += (size_t)n; return; }
        b->cap = b->cap ? b->cap * 2 : 1024;
        if (n > 0 && b->cap < b->len + (size_t)n + 1) b->cap = b->len + (size_t)n + 1;
        b->p = realloc(b->p, b->cap);
        if (!b->p) { perror("realloc"); exit(1); }
    }
}

static void jstr(struct Buf *b, const char *s)      /* JSON-escaped string */
{
    bprintf(b, "\"");
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') bprintf(b, "\\%c", c);
        else if (c < 32) bprintf(b, " ");
        else bprintf(b, "%c", c);
    }
    bprintf(b, "\"");
}

static void app_json(struct Buf *b, const struct Appliance *a)
{
    bprintf(b, "{\"id\":%d,\"name\":", a->id); jstr(b, a->name);
    bprintf(b, ",\"room\":"); jstr(b, a->room);
    bprintf(b, ",\"watts\":%g,\"hours\":%g,\"qty\":%d,\"kwh_day\":%.4f}",
            a->watts, a->hours_per_day, a->quantity, kwh_per_day(a));
}

/* ============================ summary & analysis ============================ */
static int cmp_idx_desc(const void *x, const void *y)
{
    double a = kwh_per_day(&apps[*(const int *)x]), b = kwh_per_day(&apps[*(const int *)y]);
    return (a < b) - (a > b);
}

static double total_kwh_day(void)
{
    double t = 0;
    for (int i = 0; i < n_apps; i++) t += kwh_per_day(&apps[i]);
    return t;
}

static void bill_json(struct Buf *b, const struct Bill *bl)
{
    bprintf(b, "{\"slabs\":[");
    for (int i = 0; i < bl->n; i++) {
        const struct BillLine *l = &bl->line[i];
        bprintf(b, "%s{\"label\":\"", i ? "," : "");
        if (l->to < 0) bprintf(b, "Above %g", l->from); else bprintf(b, "%g - %g", l->from, l->to);
        bprintf(b, "\",\"units\":%.3f,\"rate\":%.4f,\"amount\":%.2f}", l->units, l->rate, l->amount);
    }
    bprintf(b, "],\"energy\":%.2f,\"fixed\":%.2f,\"total\":%.2f}", bl->energy, bl->fixed, bl->total);
}

/* Rule-based saving suggestions (Module 3 logic, computed server-side). */
static void suggestions_json(struct Buf *b, double day, double units, const int *order)
{
    int first = 1;
    #define TIP(...) do { bprintf(b, first ? "\"" : ",\""); bprintf(b, __VA_ARGS__); bprintf(b, "\""); first = 0; } while (0)
    bprintf(b, "[");
    if (n_apps == 0 || day <= 0) { TIP("Add your appliances to see observations and saving suggestions."); }
    else {
        for (int k = 0; k < n_apps; k++) {
            const struct Appliance *a = &apps[order[k]];
            double share = kwh_per_day(a) / day * 100.0;
            if (share > 40.0) TIP("%s uses %.1f%% of your energy. Reducing its running hours is the biggest single saving.", a->name, share);
        }
        for (int k = 0; k < n_apps; k++) {
            const struct Appliance *a = &apps[order[k]];
            char low[30]; size_t j;
            for (j = 0; a->name[j] && j < 29; j++) low[j] = (char)tolower((unsigned char)a->name[j]);
            low[j] = 0;
            if ((strstr(low, "air cond") || strcmp(low, "ac") == 0 || strstr(low, " ac")) && a->hours_per_day > 6)
                TIP("%s runs %.1f h/day. Setting the thermostat to 24-26 C can cut its consumption noticeably.", a->name, a->hours_per_day);
            if ((strstr(low, "incandescent") || (strstr(low, "bulb") && a->watts >= 40)))
                TIP("%s is %.0f W. Replacing it with a 9 W LED gives the same light for far less energy.", a->name, a->watts);
            if (a->hours_per_day > 12 && a->watts >= 500 && !strstr(low, "fridge") && !strstr(low, "refrigerator"))
                TIP("%s is a high-power appliance running %.1f h/day. Check whether it needs to run that long.", a->name, a->hours_per_day);
        }
        /* distance to the next slab boundary */
        double prev = 0;
        for (int i = 0; i < n_slabs; i++) {
            if (slabs[i].upto > 0 && units <= slabs[i].upto) {
                double gap = slabs[i].upto - units;
                if (i + 1 < n_slabs && gap <= 15 && slabs[i + 1].rate > slabs[i].rate)
                    TIP("You are only %.1f units below the next tariff slab (%.2f per unit). Small savings now keep you in the cheaper slab.", gap, slabs[i + 1].rate);
                break;
            }
            prev = slabs[i].upto;
        }
        (void)prev;
        if (first) TIP("No single appliance dominates your usage. Keep using the ranking to spot changes over time.");
    }
    bprintf(b, "]");
    #undef TIP
}

static void summary_json(struct Buf *b, int days)
{
    int order[MAX_APPS], i;
    double day = total_kwh_day(), units = day * days;
    struct Bill bill;
    for (i = 0; i < n_apps; i++) order[i] = i;
    qsort(order, (size_t)n_apps, sizeof order[0], cmp_idx_desc);
    compute_bill(units, &bill);

    bprintf(b, "{\"days\":%d,\"kwh_day\":%.4f,\"kwh_period\":%.3f,\"top\":", days, day, units);
    if (n_apps && day > 0) {
        bprintf(b, "{\"name\":"); jstr(b, apps[order[0]].name);
        bprintf(b, ",\"share\":%.2f}", kwh_per_day(&apps[order[0]]) / day * 100.0);
    } else bprintf(b, "null");

    bprintf(b, ",\"ranking\":[");
    for (i = 0; i < n_apps; i++) {
        const struct Appliance *a = &apps[order[i]];
        bprintf(b, "%s{\"id\":%d,\"name\":", i ? "," : "", a->id); jstr(b, a->name);
        bprintf(b, ",\"kwh_day\":%.4f,\"share\":%.2f}", kwh_per_day(a), day > 0 ? kwh_per_day(a) / day * 100.0 : 0.0);
    }
    bprintf(b, "],\"rooms\":[");
    {   /* aggregate by room */
        char rn[MAX_APPS][20]; double rk[MAX_APPS]; int nr = 0, j;
        for (i = 0; i < n_apps; i++) {
            for (j = 0; j < nr; j++) if (strcmp(rn[j], apps[i].room) == 0) break;
            if (j == nr) { strcpy(rn[nr], apps[i].room); rk[nr++] = 0; }
            rk[j] += kwh_per_day(&apps[i]) * days;
        }
        for (j = 0; j < nr; j++) {            /* simple selection sort, descending */
            int m = j;
            for (i = j + 1; i < nr; i++) if (rk[i] > rk[m]) m = i;
            if (m != j) { char t[20]; double d = rk[j]; rk[j] = rk[m]; rk[m] = d; strcpy(t, rn[j]); strcpy(rn[j], rn[m]); strcpy(rn[m], t); }
        }
        for (j = 0; j < nr; j++) {
            bprintf(b, "%s{\"room\":", j ? "," : ""); jstr(b, rn[j]);
            bprintf(b, ",\"kwh_period\":%.3f,\"share\":%.2f}", rk[j], units > 0 ? rk[j] / units * 100.0 : 0.0);
        }
    }
    bprintf(b, "],\"bill\":"); bill_json(b, &bill);
    bprintf(b, ",\"suggestions\":"); suggestions_json(b, day, units, order);
    bprintf(b, "}");
}

static void months_json(struct Buf *b)
{
    static const char *nm[] = {"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
    time_t t = time(NULL); struct tm tm; double day = total_kwh_day();
    localtime_r(&t, &tm);
    bprintf(b, "[");
    for (int m = 0; m < 12; m++) {
        double kwh = day * days_in_month(tm.tm_year + 1900, m);
        struct Bill bl; compute_bill(kwh, &bl);
        bprintf(b, "%s{\"month\":\"%s\",\"days\":%d,\"kwh\":%.2f,\"bill\":%.2f,\"current\":%s}",
                m ? "," : "", nm[m], days_in_month(tm.tm_year + 1900, m), kwh, bl.total, m == tm.tm_mon ? "true" : "false");
    }
    bprintf(b, "]");
}

/* ============================== JSON body parsing ============================== */
static const char *json_find(const char *body, const char *key)
{
    char pat[48]; const char *p;
    snprintf(pat, sizeof pat, "\"%s\"", key);
    p = strstr(body, pat);
    if (!p) return NULL;
    p += strlen(pat);
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != ':') return NULL;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    return p;
}

static int json_str(const char *body, const char *key, char *out, size_t cap)
{
    const char *p = json_find(body, key); char tmp[256]; size_t j = 0;
    if (!p || *p != '"') return 0;
    for (p++; *p && *p != '"' && j + 1 < sizeof tmp; p++) {
        if (*p == '\\' && p[1]) p++;
        tmp[j++] = *p;
    }
    tmp[j] = 0;
    clean_text(out, cap, tmp);
    return 1;
}

static int json_num(const char *body, const char *key, double *out)
{
    const char *p = json_find(body, key); char *end;
    if (!p) return 0;
    if (*p == '"') p++;                           /* tolerate numbers sent as strings */
    *out = strtod(p, &end);
    return end != p && isfinite(*out);
}

static int parse_appliance(const char *body, struct Appliance *a, char *err, size_t cap)
{
    double w, h, q;
    memset(a, 0, sizeof *a);
    if (!json_str(body, "name", a->name, sizeof a->name) || !json_str(body, "room", a->room, sizeof a->room)) {
        snprintf(err, cap, "Name and room are required"); return 0;
    }
    if (!json_num(body, "watts", &w) || !json_num(body, "hours", &h) || !json_num(body, "qty", &q)) {
        snprintf(err, cap, "watts, hours and qty must be numbers"); return 0;
    }
    if (q != floor(q)) { snprintf(err, cap, "Quantity must be a whole number"); return 0; }
    a->watts = (float)w; a->hours_per_day = (float)h; a->quantity = (int)(q > 100000 ? 100000 : q);
    return validate(a, err, cap);
}

/* ============================== HTTP layer ============================== */
static const char INDEX_HTML[] =
    "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">\n"
    "<title>SmartWatt</title>\n"
    "<style>\n"
    ":root{--bg:#f6f7fb;--card:#fff;--ink:#14213d;--mut:#5c6784;--line:#e3e7f1;--acc:#f59e0b;--acc2:#1d4ed8;--bad:#c0262d}\n"
    "*{box-sizing:border-box}body{margin:0;font:15px/1.5 system-ui,Segoe UI,Roboto,sans-serif;background:var(--bg);color:var(--ink)}\n"
    "header{background:var(--ink);color:#fff;padding:18px 24px;display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:8px}\n"
    "header h1{margin:0;font-size:22px}header h1 span{color:var(--acc)}header small{color:#b8c1dc;display:block;font-size:12px}\n"
    "header a{color:#fff;background:var(--acc2);padding:8px 14px;border-radius:8px;text-decoration:none;font-weight:600}\n"
    "main{max-width:1100px;margin:0 auto;padding:20px 16px 40px}\n"
    ".cards{display:grid;grid-template-columns:repeat(auto-fit,minmax(200px,1fr));gap:14px;margin-bottom:18px}\n"
    ".card{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:16px}\n"
    ".kpi small{color:var(--mut);display:block}.kpi b{font-size:26px}.kpi i{font-style:normal;color:var(--mut);font-size:13px}\n"
    ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(320px,1fr));gap:14px;margin-bottom:18px}\n"
    "h2{font-size:16px;margin:0 0 10px}\n"
    "form{display:grid;grid-template-columns:repeat(auto-fit,minmax(130px,1fr));gap:10px;align-items:end}\n"
    "label{font-size:12px;color:var(--mut);display:block}\n"
    "input{width:100%;padding:8px;border:1px solid var(--line);border-radius:8px;font:inherit}\n"
    "button{padding:9px 14px;border:0;border-radius:8px;background:var(--acc);color:#1b1300;font-weight:700;cursor:pointer}\n"
    "button.sec{background:#e9edf8;color:var(--ink)}button.del{background:#fde8e9;color:var(--bad)}\n"
    "table{width:100%;border-collapse:collapse}th,td{padding:8px 6px;border-bottom:1px solid var(--line);text-align:left}th{font-size:12px;color:var(--mut);text-transform:uppercase}\n"
    "td.n,th.n{text-align:right}.bar{height:8px;background:var(--line);border-radius:4px;min-width:60px}.bar div{height:100%;background:var(--acc);border-radius:4px}\n"
    "#msg{color:var(--bad);min-height:20px;font-size:13px;margin-top:6px}\n"
    "ul{margin:0;padding-left:20px}li{margin:6px 0}canvas{max-width:100%}\n"
    ".ctl{display:flex;gap:8px;align-items:center;margin-bottom:12px}.ctl input{width:90px}\n"
    ".slab td{font-size:13px}\n"
    "@media print{header a,form,.noprint{display:none}}\n"
    "</style></head><body>\n"
    "<header><div><h1>Smart<span>Watt</span></h1><small>Household electricity consumption monitoring and analysis</small></div><a href=\"/report\" target=\"_blank\">Printable report</a></header>\n"
    "<main>\n"
    "<div class=\"ctl\"><label for=\"days\">Days in billing period</label><input id=\"days\" type=\"number\" min=\"1\" max=\"366\" value=\"30\"></div>\n"
    "<section class=\"cards\">\n"
    "<div class=\"card kpi\"><small>Daily usage</small><b id=\"k1\">–</b><i> kWh</i></div>\n"
    "<div class=\"card kpi\"><small>Monthly estimate</small><b id=\"k2\">–</b><i> kWh</i></div>\n"
    "<div class=\"card kpi\"><small>Estimated bill</small><b id=\"k3\">–</b></div>\n"
    "<div class=\"card kpi\"><small>Top consumer</small><b id=\"k4\" style=\"font-size:18px\">–</b><i id=\"k4s\"></i></div>\n"
    "</section>\n"
    "<section class=\"card\" style=\"margin-bottom:18px\"><h2 id=\"ftitle\">Add appliance</h2>\n"
    "<form id=\"f\"><div><label>Name</label><input name=\"name\" required maxlength=\"29\"></div><div><label>Room</label><input name=\"room\" required maxlength=\"19\"></div>\n"
    "<div><label>Watts</label><input name=\"watts\" type=\"number\" step=\"any\" required></div><div><label>Hours / day</label><input name=\"hours\" type=\"number\" step=\"any\" required></div>\n"
    "<div><label>Quantity</label><input name=\"qty\" type=\"number\" value=\"1\" required></div>\n"
    "<div><button>Save</button> <button type=\"button\" class=\"sec\" id=\"cancel\" hidden>Cancel</button></div></form><div id=\"msg\"></div></section>\n"
    "<div class=\"grid\">\n"
    "<section class=\"card\"><h2>Appliances</h2><table><thead><tr><th>Name</th><th>Room</th><th class=\"n\">W</th><th class=\"n\">Hrs</th><th class=\"n\">Qty</th><th class=\"n\">kWh/day</th><th></th></tr></thead><tbody id=\"rows\"></tbody></table></section>\n"
    "<section class=\"card\"><h2>Usage share</h2><canvas id=\"donut\" width=\"360\" height=\"240\"></canvas><table id=\"share\"></table></section>\n"
    "</div>\n"
    "<div class=\"grid\">\n"
    "<section class=\"card\"><h2>Room-wise (kWh/month)</h2><table id=\"rooms\"></table></section>\n"
    "<section class=\"card\"><h2>Month comparison (kWh)</h2><canvas id=\"months\" width=\"420\" height=\"240\"></canvas></section>\n"
    "</div>\n"
    "<div class=\"grid\">\n"
    "<section class=\"card\"><h2>Saving suggestions</h2><ul id=\"tips\"></ul></section>\n"
    "<section class=\"card\"><h2>Bill breakdown</h2><table class=\"slab\"><thead><tr><th>Slab</th><th class=\"n\">Units</th><th class=\"n\">Rate</th><th class=\"n\">Amount</th></tr></thead><tbody id=\"slabs\"></tbody></table></section>\n"
    "</div></main>\n"
    "<script>\n"
    "const $=id=>document.getElementById(id);let editing=null,apps=[];\n"
    "const esc=s=>String(s).replace(/[&<>\"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','\"':'&quot;',\"'\":'&#39;'}[c]));\n"
    "const COL=['#f59e0b','#1d4ed8','#10b981','#e11d48','#7c3aed','#0891b2','#84cc16','#f97316'];\n"
    "const money=v=>'₹'+v.toLocaleString('en-IN',{minimumFractionDigits:2,maximumFractionDigits:2});\n"
    "async function api(m,u,b){const r=await fetch(u,{method:m,headers:{'Content-Type':'application/json'},body:b?JSON.stringify(b):undefined});const j=await r.json().catch(()=>({}));if(!r.ok)throw new Error(j.error||r.statusText);return j}\n"
    "async function load(){\n"
    " const d=Math.max(1,Math.min(366,+$('days').value||30));\n"
    " const [a,s,m]=await Promise.all([api('GET','/api/appliances'),api('GET','/api/summary?days='+d),api('GET','/api/months')]);\n"
    " apps=a;$('k1').textContent=s.kwh_day.toFixed(2);$('k2').textContent=s.kwh_period.toFixed(1);$('k3').textContent=money(s.bill.total);\n"
    " $('k4').textContent=s.top?s.top.name:'–';$('k4s').textContent=s.top?' '+s.top.share.toFixed(1)+'%':'';\n"
    " $('rows').innerHTML=a.map(x=>`<tr><td>${esc(x.name)}</td><td>${esc(x.room)}</td><td class=\"n\">${x.watts}</td><td class=\"n\">${x.hours}</td><td class=\"n\">${x.qty}</td><td class=\"n\">${x.kwh_day.toFixed(2)}</td><td class=\"n\" style=\"white-space:nowrap\"><button class=\"sec\" onclick=\"edit(${x.id})\">Edit</button> <button class=\"del\" onclick=\"del(${x.id})\">×</button></td></tr>`).join('')||'<tr><td colspan=\"7\">No appliances yet.</td></tr>';\n"
    " $('share').innerHTML=s.ranking.map((x,i)=>`<tr><td><span style=\"color:${COL[i%8]}\">●</span> ${esc(x.name)}</td><td class=\"n\">${x.kwh_day.toFixed(2)}</td><td class=\"n\">${x.share.toFixed(1)}%</td><td style=\"width:35%\"><div class=\"bar\"><div style=\"width:${x.share}%;background:${COL[i%8]}\"></div></div></td></tr>`).join('');\n"
    " $('rooms').innerHTML=s.rooms.map(r=>`<tr><td>${esc(r.room)}</td><td class=\"n\">${r.kwh_period.toFixed(1)}</td><td class=\"n\">${r.share.toFixed(1)}%</td></tr>`).join('');\n"
    " $('tips').innerHTML=s.suggestions.map(t=>`<li>${esc(t)}</li>`).join('');\n"
    " $('slabs').innerHTML=s.bill.slabs.filter(x=>x.units>0).map(x=>`<tr><td>${esc(x.label)}</td><td class=\"n\">${x.units.toFixed(1)}</td><td class=\"n\">${x.rate.toFixed(2)}</td><td class=\"n\">${x.amount.toFixed(2)}</td></tr>`).join('')+`<tr><td colspan=\"3\">Fixed charges</td><td class=\"n\">${s.bill.fixed.toFixed(2)}</td></tr><tr><th colspan=\"3\">Total</th><th class=\"n\">${s.bill.total.toFixed(2)}</th></tr>`;\n"
    " donut(s.ranking);bars(m);\n"
    "}\n"
    "function donut(r){const c=$('donut'),g=c.getContext('2d');g.clearRect(0,0,c.width,c.height);let a=-Math.PI/2;const t=r.reduce((p,x)=>p+x.kwh_day,0);if(!t)return;\n"
    " r.forEach((x,i)=>{const w=x.kwh_day/t*2*Math.PI;g.beginPath();g.moveTo(120,120);g.arc(120,120,110,a,a+w);g.fillStyle=COL[i%8];g.fill();a+=w});\n"
    " g.beginPath();g.arc(120,120,60,0,7);g.fillStyle='#fff';g.fill();g.fillStyle='#14213d';g.font='bold 18px system-ui';g.textAlign='center';g.fillText(t.toFixed(2),120,120);g.font='12px system-ui';g.fillText('kWh/day',120,138)}\n"
    "function bars(m){const c=$('months'),g=c.getContext('2d');g.clearRect(0,0,c.width,c.height);const mx=Math.max(1,...m.map(x=>x.kwh)),w=c.width/m.length;\n"
    " m.forEach((x,i)=>{const h=x.kwh/mx*180;g.fillStyle=x.current?'#f59e0b':'#1d4ed8';g.fillRect(i*w+6,200-h,w-12,h);g.fillStyle='#5c6784';g.font='11px system-ui';g.textAlign='center';g.fillText(x.month,i*w+w/2,218);g.fillText(Math.round(x.kwh),i*w+w/2,194-h)})}\n"
    "$('f').onsubmit=async e=>{e.preventDefault();const f=new FormData(e.target),b={name:f.get('name'),room:f.get('room'),watts:+f.get('watts'),hours:+f.get('hours'),qty:+f.get('qty')};\n"
    " try{$('msg').textContent='';editing?await api('PUT','/api/appliances/'+editing,b):await api('POST','/api/appliances',b);reset();load()}catch(x){$('msg').textContent=x.message}};\n"
    "function edit(id){const x=apps.find(a=>a.id==id),f=$('f');editing=id;for(const k of['name','room','watts','hours','qty'])f[k].value=x[k];$('ftitle').textContent='Edit appliance';$('cancel').hidden=false;scrollTo(0,0)}\n"
    "function reset(){editing=null;$('f').reset();$('f').qty.value=1;$('ftitle').textContent='Add appliance';$('cancel').hidden=true}\n"
    "$('cancel').onclick=reset;\n"
    "async function del(id){if(confirm('Delete this appliance?')){await api('DELETE','/api/appliances/'+id);load()}}\n"
    "$('days').onchange=load;load().catch(e=>$('msg').textContent=e.message);\n"
    "</script></body></html>\n"
;
static const char REPORT_HTML[] =
    "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><title>SmartWatt Report</title>\n"
    "<style>body{font:15px/1.5 system-ui,sans-serif;max-width:800px;margin:30px auto;padding:0 16px;color:#14213d}h1 span{color:#f59e0b}table{width:100%;border-collapse:collapse;margin:8px 0 20px}th,td{padding:6px;border-bottom:1px solid #ddd;text-align:left}.n{text-align:right}button{padding:8px 14px}@media print{button{display:none}}</style></head><body>\n"
    "<button onclick=\"print()\">Print</button> <a href=\"/\">Back</a>\n"
    "<h1>Smart<span>Watt</span> Summary Report</h1><p id=\"meta\"></p><div id=\"out\">Loading…</div>\n"
    "<script>\n"
    "const esc=s=>String(s).replace(/[&<>\"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','\"':'&quot;',\"'\":'&#39;'}[c]));\n"
    "fetch('/api/summary?days=30').then(r=>r.json()).then(s=>{\n"
    "document.getElementById('meta').textContent='Generated '+new Date().toLocaleString()+' · 30-day period';\n"
    "document.getElementById('out').innerHTML=`<h3>Totals</h3><table><tr><td>Daily usage</td><td class=\"n\">${s.kwh_day.toFixed(2)} kWh</td></tr><tr><td>Monthly usage</td><td class=\"n\">${s.kwh_period.toFixed(1)} kWh</td></tr><tr><td>Estimated bill</td><td class=\"n\">₹${s.bill.total.toFixed(2)}</td></tr></table>\n"
    "<h3>Appliances ranked by usage</h3><table><tr><th>Appliance</th><th class=\"n\">kWh/day</th><th class=\"n\">Share</th></tr>${s.ranking.map(x=>`<tr><td>${esc(x.name)}</td><td class=\"n\">${x.kwh_day.toFixed(2)}</td><td class=\"n\">${x.share.toFixed(1)}%</td></tr>`).join('')}</table>\n"
    "<h3>Rooms</h3><table>${s.rooms.map(r=>`<tr><td>${esc(r.room)}</td><td class=\"n\">${r.kwh_period.toFixed(1)} kWh</td><td class=\"n\">${r.share.toFixed(1)}%</td></tr>`).join('')}</table>\n"
    "<h3>Bill breakdown</h3><table>${s.bill.slabs.filter(x=>x.units>0).map(x=>`<tr><td>${esc(x.label)}</td><td class=\"n\">${x.units.toFixed(1)} @ ${x.rate.toFixed(2)}</td><td class=\"n\">${x.amount.toFixed(2)}</td></tr>`).join('')}<tr><td>Fixed charges</td><td></td><td class=\"n\">${s.bill.fixed.toFixed(2)}</td></tr></table>\n"
    "<h3>Suggestions</h3><ul>${s.suggestions.map(t=>`<li>${esc(t)}</li>`).join('')}</ul>`});\n"
    "</script></body></html>\n"
;

static void send_all(int fd, const char *p, size_t n)
{
    while (n > 0) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w <= 0) return;
        p += w; n -= (size_t)w;
    }
}

static void respond(int fd, int code, const char *type, const char *body, size_t len)
{
    const char *txt = code == 200 ? "OK" : code == 201 ? "Created" : code == 400 ? "Bad Request" :
                      code == 404 ? "Not Found" : code == 405 ? "Method Not Allowed" : "Error";
    char h[256];
    int n = snprintf(h, sizeof h, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Cache-Control: no-store\r\nConnection: close\r\n\r\n", code, txt, type, len);
    send_all(fd, h, (size_t)n);
    send_all(fd, body, len);
}

static void respond_error(int fd, int code, const char *msg)
{
    struct Buf b = {0};
    bprintf(&b, "{\"error\":"); jstr(&b, msg); bprintf(&b, "}");
    respond(fd, code, "application/json", b.p, b.len);
    free(b.p);
}

static void respond_buf(int fd, int code, struct Buf *b)
{
    respond(fd, code, "application/json", b->p ? b->p : "", b->len);
    free(b->p);
}

static void route(int fd, const char *method, char *path, const char *body)
{
    struct Buf b = {0}; char err[100];
    char *query = strchr(path, '?');
    if (query) *query++ = 0;

    if (strcmp(path, "/") == 0 && strcmp(method, "GET") == 0)
        { respond(fd, 200, "text/html; charset=utf-8", INDEX_HTML, sizeof INDEX_HTML - 1); return; }
    if (strcmp(path, "/report") == 0 && strcmp(method, "GET") == 0)
        { respond(fd, 200, "text/html; charset=utf-8", REPORT_HTML, sizeof REPORT_HTML - 1); return; }

    if (strcmp(path, "/api/summary") == 0 && strcmp(method, "GET") == 0) {
        int days = 30; const char *d = query ? strstr(query, "days=") : NULL;
        if (d) days = atoi(d + 5);
        if (days < 1 || days > 366) { respond_error(fd, 400, "days must be 1-366"); return; }
        summary_json(&b, days); respond_buf(fd, 200, &b); return;
    }
    if (strcmp(path, "/api/months") == 0 && strcmp(method, "GET") == 0) { months_json(&b); respond_buf(fd, 200, &b); return; }
    if (strcmp(path, "/api/tariff") == 0 && strcmp(method, "GET") == 0) {
        bprintf(&b, "{\"fixed\":%g,\"slabs\":[", fixed_charge);
        for (int i = 0; i < n_slabs; i++) bprintf(&b, "%s{\"upto\":%g,\"rate\":%g}", i ? "," : "", slabs[i].upto, slabs[i].rate);
        bprintf(&b, "]}"); respond_buf(fd, 200, &b); return;
    }

    if (strcmp(path, "/api/appliances") == 0) {
        if (strcmp(method, "GET") == 0) {
            bprintf(&b, "[");
            for (int i = 0; i < n_apps; i++) { if (i) bprintf(&b, ","); app_json(&b, &apps[i]); }
            bprintf(&b, "]"); respond_buf(fd, 200, &b); return;
        }
        if (strcmp(method, "POST") == 0) {
            struct Appliance a;
            if (n_apps >= MAX_APPS) { respond_error(fd, 400, "Appliance limit reached"); return; }
            if (!parse_appliance(body, &a, err, sizeof err)) { respond_error(fd, 400, err); return; }
            a.id = next_id++; apps[n_apps++] = a; save_apps();
            app_json(&b, &a); respond_buf(fd, 201, &b); return;
        }
        respond_error(fd, 405, "Method not allowed"); return;
    }

    if (strncmp(path, "/api/appliances/", 16) == 0) {
        int id = atoi(path + 16), i = find_idx(id);
        if (i < 0) { respond_error(fd, 404, "Appliance not found"); return; }
        if (strcmp(method, "GET") == 0) { app_json(&b, &apps[i]); respond_buf(fd, 200, &b); return; }
        if (strcmp(method, "PUT") == 0) {
            struct Appliance a;
            if (!parse_appliance(body, &a, err, sizeof err)) { respond_error(fd, 400, err); return; }
            a.id = id; apps[i] = a; save_apps();
            app_json(&b, &a); respond_buf(fd, 200, &b); return;
        }
        if (strcmp(method, "DELETE") == 0) {
            memmove(&apps[i], &apps[i + 1], (size_t)(n_apps - i - 1) * sizeof apps[0]);
            n_apps--; save_apps();
            bprintf(&b, "{\"deleted\":%d}", id); respond_buf(fd, 200, &b); return;
        }
        respond_error(fd, 405, "Method not allowed"); return;
    }
    respond_error(fd, 404, "Not found");
}

#define REQ_MAX 16384
static void handle_client(int fd)
{
    static char req[REQ_MAX + 1];
    size_t got = 0, hdr_end = 0, clen = 0;
    struct timeval tv = {5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    while (got < REQ_MAX) {
        ssize_t r = recv(fd, req + got, REQ_MAX - got, 0);
        if (r <= 0) return;
        got += (size_t)r; req[got] = 0;
        char *e = strstr(req, "\r\n\r\n");
        if (e && !hdr_end) {
            hdr_end = (size_t)(e - req) + 4;
            for (char *h = req; h < e; h++)
                if (strncasecmp(h, "\r\nContent-Length:", 17) == 0) { clen = (size_t)atol(h + 17); break; }
            if (hdr_end + clen > REQ_MAX) { respond_error(fd, 400, "Request too large"); return; }
        }
        if (hdr_end && got >= hdr_end + clen) break;
    }
    if (!hdr_end) { respond_error(fd, 400, "Bad request"); return; }
    req[hdr_end + clen] = 0;

    char method[8], path[256];
    if (sscanf(req, "%7s %255s", method, path) != 2) { respond_error(fd, 400, "Bad request"); return; }
    route(fd, method, path, req + hdr_end);
}

static int run_server(int port)
{
    int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in addr;
    if (s < 0) { perror("socket"); return 1; }
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET; addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);           /* local only: no login system */
    if (bind(s, (struct sockaddr *)&addr, sizeof addr) < 0) { perror("bind"); return 1; }
    if (listen(s, 16) < 0) { perror("listen"); return 1; }
    printf("SmartWatt running at http://localhost:%d  (%d appliances loaded, Ctrl+C to stop)\n", port, n_apps);
    for (;;) {
        int c = accept(s, NULL, NULL);
        if (c < 0) { if (errno == EINTR) continue; perror("accept"); break; }
        handle_client(c);
        close(c);
    }
    return 0;
}

/* ================================ self tests ================================ */
static int fails = 0;
#define CHECK(cond, msg) do { if (cond) printf("  PASS  %s\n", msg); else { printf("  FAIL  %s\n", msg); fails++; } } while (0)
#define NEAR(a, b) (fabs((a) - (b)) < 0.005)

static void add_test(const char *n, const char *r, float w, float h, int q)
{
    struct Appliance a; memset(&a, 0, sizeof a);
    snprintf(a.name, sizeof a.name, "%s", n); snprintf(a.room, sizeof a.room, "%s", r);
    a.watts = w; a.hours_per_day = h; a.quantity = q; a.id = next_id++;
    apps[n_apps++] = a;
}

static int run_tests(void)
{
    struct Appliance a; struct Bill bl; char err[100]; struct Buf b = {0};
    default_tariff(); n_apps = 0; next_id = 1;

    printf("Validation\n");
    CHECK(!parse_appliance("{\"name\":\"X\",\"room\":\"R\",\"watts\":-5,\"hours\":2,\"qty\":1}", &a, err, sizeof err), "negative wattage rejected");
    CHECK(!parse_appliance("{\"name\":\"X\",\"room\":\"R\",\"watts\":50,\"hours\":25,\"qty\":1}", &a, err, sizeof err), "hours above 24 rejected");
    CHECK(!parse_appliance("{\"name\":\"X\",\"room\":\"R\",\"watts\":50,\"hours\":2,\"qty\":0}", &a, err, sizeof err), "zero quantity rejected");
    CHECK(!parse_appliance("{\"name\":\"\",\"room\":\"R\",\"watts\":50,\"hours\":2,\"qty\":1}", &a, err, sizeof err), "empty name rejected");
    CHECK(parse_appliance("{\"name\":\"Fan\",\"room\":\"Hall\",\"watts\":75,\"hours\":8,\"qty\":1}", &a, err, sizeof err), "valid record accepted");

    printf("Calculation (project slide sample data)\n");
    add_test("Ceiling fan", "Bedroom", 75, 8, 1);
    add_test("LED bulb", "Hall", 9, 6, 5);
    add_test("Television", "Hall", 100, 4, 1);
    add_test("Air conditioner", "Bedroom", 1500, 3, 1);
    CHECK(NEAR(kwh_per_day(&apps[0]), 0.60), "ceiling fan = 0.60 kWh/day");
    CHECK(NEAR(kwh_per_day(&apps[1]), 0.27), "LED bulbs = 0.27 kWh/day");
    CHECK(NEAR(total_kwh_day(), 5.77), "total = 5.77 kWh/day");
    CHECK(NEAR(total_kwh_day() * 30, 173.1), "monthly = 173.1 kWh");
    CHECK(fabs(kwh_per_day(&apps[3]) / total_kwh_day() * 100 - 78.0) < 0.05, "air conditioner share = 78.0%");

    printf("Tariff slabs (boundaries)\n");
    compute_bill(100, &bl);   CHECK(NEAR(bl.total, 0.0),    "100 units -> 0.00");
    compute_bill(101, &bl);   CHECK(NEAR(bl.total, 2.35),   "101 units -> 2.35");
    compute_bill(200, &bl);   CHECK(NEAR(bl.total, 235.0),  "200 units -> 235.00");
    compute_bill(201, &bl);   CHECK(NEAR(bl.total, 239.70), "201 units -> 239.70");
    compute_bill(400, &bl);   CHECK(NEAR(bl.total, 1175.0), "400 units -> 1175.00");
    compute_bill(173.1, &bl); CHECK(NEAR(bl.total, 171.785), "173.1 units -> 171.79");
    compute_bill(0, &bl);     CHECK(NEAR(bl.total, 0.0),    "0 units -> 0.00");

    printf("File handling\n");
    save_apps(); n_apps = 0; load_apps();
    CHECK(n_apps == 4 && NEAR(total_kwh_day(), 5.77), "save and reload restores records");
    remove(APP_FILE);

    printf("JSON output\n");
    summary_json(&b, 30);
    CHECK(b.p && strstr(b.p, "\"top\":{\"name\":\"Air conditioner\",\"share\":77.99") != NULL, "summary reports top consumer");
    CHECK(strstr(b.p, "uses 78.0%") != NULL, "40% rule suggestion fires");
    free(b.p);

    printf("\n%s (%d failure%s)\n", fails ? "TESTS FAILED" : "ALL TESTS PASSED", fails, fails == 1 ? "" : "s");
    return fails != 0;
}

int main(int argc, char **argv)
{
    int port = 8080;
    signal(SIGPIPE, SIG_IGN);
    if (argc > 1 && strcmp(argv[1], "--test") == 0) return run_tests();
    if (argc > 1) { port = atoi(argv[1]); if (port < 1 || port > 65535) { fprintf(stderr, "usage: %s [port | --test]\n", argv[0]); return 1; } }
    load_tariff();
    load_apps();
    return run_server(port);
}
