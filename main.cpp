#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits.h>
#include <set>
#include <string>
#include <sys/time.h>
#include <unistd.h>

extern "C" {
#include "lua/lprefix.h"
#include "lua/lua.hpp"
#include "lua/ldebug.h"
#include "lua/ldo.h"
#include "lua/lgc.h"
#include "lua/lmem.h"
#include "lua/lobject.h"
#include "lua/lstate.h"
#include "lua/lstring.h"
#include "lua/ltable.h"
#include "lua/lvm.h"
}

/*
 * Injection model (hookso replacep):
 *   target's luaH_get / luaC_step / ...  -->  new_lua*_ in this .so
 *   new_* then calls this .so's instrumented lua*_ (vendored lua/*.c).
 * Counters and check_hash_table live in those vendored sources so they see
 * internal paths (singlestep, freeobj, short-string reuse, rehash).
 * The new_* wrappers only gate activity, flush periodic stats, and forward.
 */

extern "C" const TValue *luaH_get(Table *t, const TValue *key);

const int open_debug = 0;

#define WLOG(...) if (open_debug) {wlog("[DEBUG] ", __FILE__, __FUNCTION__, __LINE__, __VA_ARGS__);}
#define WERR(...) if (open_debug) {wlog("[ERROR] ", __FILE__, __FUNCTION__, __LINE__, __VA_ARGS__);}

void wlog(const char *header, const char *file, const char *func, int pos, const char *fmt, ...) {
    FILE *pLog = fopen("wlua.log", "a+");
    if (pLog == nullptr) {
        return;
    }

    time_t clock1 = time(nullptr);
    struct tm tptr;
    localtime_r(&clock1, &tptr);

    struct timeval tv;
    gettimeofday(&tv, nullptr);

    fprintf(pLog, "===========================[%d.%d.%d, %d.%d.%d %lld]%s:%d,%s:===========================\n%s",
            tptr.tm_year + 1900, tptr.tm_mon + 1,
            tptr.tm_mday, tptr.tm_hour, tptr.tm_min,
            tptr.tm_sec, static_cast<long long>(tv.tv_sec * 1000LL + tv.tv_usec / 1000LL),
            file, pos, func, header);

    va_list ap;
    va_start(ap, fmt);
    vfprintf(pLog, fmt, ap);
    fprintf(pLog, "\n");
    va_end(ap);

    va_start(ap, fmt);
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);

    fclose(pLog);
}

// Fallback nilobject to prevent null pointer dereference before set_lua_nilobject is invoked
static const TValue s_default_nilobject = { { nullptr }, LUA_TNIL };

__attribute__((constructor)) static void wlua_init() {
    if (!luaO_nilobject_p) {
        luaO_nilobject_p = const_cast<TValue*>(&s_default_nilobject);
    }
}

extern "C" void set_lua_nilobject(TValue *p) {
    luaO_nilobject_p = p;
}

extern "C" Node *mainposition(const Table *t, const TValue *key);
extern "C" int currentline(CallInfo *ci);

/* Shared with instrumented lua/*.c — must keep C linkage (plain names). */
extern "C" {

int g_wlua_enabled = 1; /* master switch: 0 after prepare_unload */

int g_config_output_json = 0; /* 0 = text (default), 1 = JSON lines */

char g_config_msg_file_name_buf[PATH_MAX] = "wlua_result.log";

time_t g_config_inter_last_time = 0;
int g_config_inter_time = 60;

int g_config_map_check = 1;
int g_config_map_check_min_size = 128;
int g_config_map_check_scale = 20; // 20%

int g_config_map_getset = 1;
int g_config_map_getset_get_num = 0;
int g_config_map_getset_set_num = 0;

int g_config_gc = 1;
int g_config_gc_fullgc_num = 0;
int g_config_gc_step_num = 0;
int g_config_gc_singlestep_num = 0;
lu_mem g_config_gc_singlestep_size = 0;
int g_config_gc_markobj_num = 0;
int g_config_gc_newobj_num = 0;
int g_config_gc_freeobj_num = 0;

int g_config_string = 1;
int g_config_string_alloc = 0;
int g_config_string_alloc_cache = 0;
int g_config_string_alloc_short = 0;
size_t g_config_string_alloc_short_size = 0;
int g_config_string_alloc_short_reuse = 0;
size_t g_config_string_alloc_short_reuse_size = 0;
int g_config_string_alloc_long = 0;
size_t g_config_string_alloc_long_size = 0;

} // extern "C"

static std::set<std::string> g_msg;
static int g_logging_enabled = 1;

static const char *msg_file_name() {
    return g_config_msg_file_name_buf;
}

extern "C" void config_msg_file_name(const char *s) {
    if (!s || !s[0]) {
        return;
    }
    /* Copy path; prefer absolute paths from start.sh so the target CWD is not used. */
    snprintf(g_config_msg_file_name_buf, sizeof(g_config_msg_file_name_buf), "%s", s);
    g_config_msg_file_name_buf[sizeof(g_config_msg_file_name_buf) - 1] = '\0';
}

extern "C" void config_inter_time(int n) {
    if (n < 0) {
        n = 0;
    }
    g_config_inter_time = n;
}

extern "C" void config_map_check(int n) {
    g_config_map_check = n ? 1 : 0;
}

extern "C" void config_map_check_min_size(int n) {
    if (n < 0) {
        n = 0;
    }
    g_config_map_check_min_size = n;
}

extern "C" void config_map_check_scale(int n) {
    if (n < 0) {
        n = 0;
    }
    if (n > 100) {
        n = 100;
    }
    g_config_map_check_scale = n;
}

extern "C" void config_map_getset(int n) {
    g_config_map_getset = n ? 1 : 0;
}

extern "C" void config_gc(int n) {
    g_config_gc = n ? 1 : 0;
}

extern "C" void config_string(int n) {
    g_config_string = n ? 1 : 0;
}

extern "C" void config_output_json(int n) {
    g_config_output_json = n ? 1 : 0;
}

static void json_escape_to(char *dst, size_t dstsz, const char *src) {
    size_t o = 0;
    if (!src) {
        src = "";
    }
    for (size_t i = 0; src[i] && o + 2 < dstsz; ++i) {
        unsigned char c = static_cast<unsigned char>(src[i]);
        if (c == '"' || c == '\\') {
            if (o + 3 >= dstsz) {
                break;
            }
            dst[o++] = '\\';
            dst[o++] = static_cast<char>(c);
        } else if (c < 0x20) {
            if (o + 7 >= dstsz) {
                break;
            }
            o += static_cast<size_t>(snprintf(dst + o, dstsz - o, "\\u%04x", c));
        } else {
            dst[o++] = static_cast<char>(c);
        }
    }
    dst[o] = '\0';
}

static void format_timestamp(char *buf, size_t bufsz, time_t clock) {
    struct tm tptr;
    localtime_r(&clock, &tptr);
    snprintf(buf, bufsz, "%d.%d.%d,%d:%d:%d",
             tptr.tm_year + 1900, tptr.tm_mon + 1, tptr.tm_mday,
             tptr.tm_hour, tptr.tm_min, tptr.tm_sec);
}

void add_result(const std::string &str, bool uniq) {
    if (!g_logging_enabled || !g_wlua_enabled) {
        return;
    }
    if (uniq && g_msg.find(str) != g_msg.end()) {
        return;
    }
    g_msg.insert(str);

    FILE *fptr = fopen(msg_file_name(), "a");
    if (!fptr) {
        WERR("open file %s fail", msg_file_name());
        return;
    }

    time_t clock = time(nullptr);
    char ts[64];
    format_timestamp(ts, sizeof(ts), clock);

    if (g_config_output_json) {
        char esc[1024];
        json_escape_to(esc, sizeof(esc), str.c_str());
        fprintf(fptr, "{\"ts\":\"%s\",\"type\":\"event\",\"msg\":\"%s\"}\n", ts, esc);
    } else {
        fprintf(fptr, "[%s]%s\n", ts, str.c_str());
    }
    fclose(fptr);
}

static void add_result_raw_line(const char *line, bool uniq_key) {
    if (!g_logging_enabled || !g_wlua_enabled) {
        return;
    }
    if (uniq_key) {
        if (g_msg.find(line) != g_msg.end()) {
            return;
        }
        g_msg.insert(line);
    }
    FILE *fptr = fopen(msg_file_name(), "a");
    if (!fptr) {
        WERR("open file %s fail", msg_file_name());
        return;
    }
    fputs(line, fptr);
    if (line[0] && line[strlen(line) - 1] != '\n') {
        fputc('\n', fptr);
    }
    fclose(fptr);
}

extern "C" void check_hash_table(lua_State *L, Table *t) {
    if (!g_wlua_enabled || g_config_map_check == 0) {
        return;
    }
    int total_size = allocsizenode(t);
    if (total_size < g_config_map_check_min_size) {
        WLOG("check_hash_table no need %p %d %d", t, total_size, g_config_map_check_min_size);
        return;
    }
    Node *n = t->node;
    int j;
    int total = 0;
    CallInfo *ci = L->ci;
    if (!ci) {
        WLOG("check_hash_table no CallInfo %p", t);
        return;
    }
    StkId func = ci->func;
    if (!func) {
        WLOG("check_hash_table no func %p", t);
        return;
    }
    if (!isLua(ci) || !ttisLclosure(func)) {
        WLOG("check_hash_table not Lua closure %p", t);
        return;
    }
    LClosure *cl = clLvalue(func);
    if (!cl) {
        WLOG("check_hash_table no Closure %p", t);
        return;
    }
    Proto *p = cl->p;
    if (!p) {
        WLOG("check_hash_table no Proto %p", t);
        return;
    }
    int maxline = 0;
    for (j = total_size - 1; j >= 0; j--) {
        Node *old = n + j;
        if (!ttisnil(gval(old))) {
            if (gnext(old) == 0) {
                Node *othern = mainposition(t, gkey(old));
                int line = 0;
                for (;;) {
                    int nx = gnext(othern);
                    line++;
                    if (nx == 0)
                        break;
                    othern += nx;
                }
                WLOG("check_hash_table get line %p %d", t, line);
                if (line > maxline) {
                    maxline = line;
                }
            }
            total++;
        }
    }
    WLOG("check_hash_table get maxline %p %d %d", t, maxline, total);
    if (maxline < total * g_config_map_check_scale / 100) {
        return;
    }
    int line = currentline(ci);
    const char *source = p->source ? getstr(p->source) : "=?";

    time_t clock = time(nullptr);
    char ts[64];
    format_timestamp(ts, sizeof(ts), clock);

    if (g_config_output_json) {
        char esc_src[512];
        json_escape_to(esc_src, sizeof(esc_src), source);
        char linebuf[768];
        snprintf(linebuf, sizeof(linebuf),
                 "{\"ts\":\"%s\",\"type\":\"hash_collision\",\"max\":%d,\"total\":%d,\"source\":\"%s\",\"line\":%d}",
                 ts, maxline, total, esc_src, line);
        add_result_raw_line(linebuf, true);
    } else {
        char buff[512] = {0};
        snprintf(buff, sizeof(buff) - 1, "table hash collision max=%d total=%d at %s:%d", maxline, total, source, line);
        add_result(buff, true);
    }
}

void check_inter(lua_State *L) {
    (void)L;
    if (!g_wlua_enabled || !g_logging_enabled) {
        return;
    }
    time_t clock = time(nullptr);
    if (g_config_inter_time > 0 && clock < g_config_inter_last_time + g_config_inter_time) {
        return;
    }
    g_config_inter_last_time = clock;

    char ts[64];
    format_timestamp(ts, sizeof(ts), clock);
    char buff[768] = {0};

    if (g_config_map_getset != 0) {
        if (g_config_output_json) {
            snprintf(buff, sizeof(buff) - 1,
                     "{\"ts\":\"%s\",\"type\":\"table_stats\",\"get\":%d,\"set\":%d}",
                     ts, g_config_map_getset_get_num, g_config_map_getset_set_num);
            add_result_raw_line(buff, false);
        } else {
            snprintf(buff, sizeof(buff) - 1, "table get=%d set=%d", g_config_map_getset_get_num,
                     g_config_map_getset_set_num);
            add_result(buff, false);
        }
        g_config_map_getset_get_num = 0;
        g_config_map_getset_set_num = 0;
    }

    if (g_config_gc != 0) {
        if (g_config_output_json) {
            snprintf(buff, sizeof(buff) - 1,
                     "{\"ts\":\"%s\",\"type\":\"gc_stats\",\"fullgc\":%d,\"step\":%d,\"singlestep\":%d,"
                     "\"singlestep_freesize_kb\":%d,\"marked_obj\":%d,\"new_obj\":%d,\"free_obj\":%d}",
                     ts, g_config_gc_fullgc_num, g_config_gc_step_num, g_config_gc_singlestep_num,
                     static_cast<int>(g_config_gc_singlestep_size / 1024), g_config_gc_markobj_num,
                     g_config_gc_newobj_num, g_config_gc_freeobj_num);
            add_result_raw_line(buff, false);
        } else {
            snprintf(buff, sizeof(buff) - 1,
                     "gc fullgc=%d step=%d singlestep=%d singlestep-freesize=%dKB marked-obj=%d new-obj=%d free-obj=%d",
                     g_config_gc_fullgc_num, g_config_gc_step_num, g_config_gc_singlestep_num,
                     static_cast<int>(g_config_gc_singlestep_size / 1024), g_config_gc_markobj_num,
                     g_config_gc_newobj_num, g_config_gc_freeobj_num);
            add_result(buff, false);
        }
        g_config_gc_fullgc_num = 0;
        g_config_gc_step_num = 0;
        g_config_gc_singlestep_num = 0;
        g_config_gc_singlestep_size = 0;
        g_config_gc_markobj_num = 0;
        g_config_gc_newobj_num = 0;
        g_config_gc_freeobj_num = 0;
    }

    if (g_config_string != 0) {
        if (g_config_output_json) {
            snprintf(buff, sizeof(buff) - 1,
                     "{\"ts\":\"%s\",\"type\":\"string_stats\",\"alloc\":%d,\"cache\":%d,\"short\":%d,"
                     "\"short_reuse\":%d,\"long\":%d,\"short_size_kb\":%d,\"short_reuse_size_kb\":%d,"
                     "\"long_size_kb\":%d}",
                     ts, g_config_string_alloc, g_config_string_alloc_cache, g_config_string_alloc_short,
                     g_config_string_alloc_short_reuse, g_config_string_alloc_long,
                     static_cast<int>(g_config_string_alloc_short_size / 1024),
                     static_cast<int>(g_config_string_alloc_short_reuse_size / 1024),
                     static_cast<int>(g_config_string_alloc_long_size / 1024));
            add_result_raw_line(buff, false);
        } else {
            snprintf(buff, sizeof(buff) - 1,
                     "string alloc=%d cache=%d short=%d short-reuse=%d long=%d short-size=%dKB short-reuse-size=%dKB long-size=%dKB",
                     g_config_string_alloc, g_config_string_alloc_cache, g_config_string_alloc_short,
                     g_config_string_alloc_short_reuse, g_config_string_alloc_long,
                     static_cast<int>(g_config_string_alloc_short_size / 1024),
                     static_cast<int>(g_config_string_alloc_short_reuse_size / 1024),
                     static_cast<int>(g_config_string_alloc_long_size / 1024));
            add_result(buff, false);
        }
        g_config_string_alloc = 0;
        g_config_string_alloc_cache = 0;
        g_config_string_alloc_short = 0;
        g_config_string_alloc_short_reuse = 0;
        g_config_string_alloc_long = 0;
        g_config_string_alloc_short_size = 0;
        g_config_string_alloc_short_reuse_size = 0;
        g_config_string_alloc_long_size = 0;
    }
}

/* Force a stats flush regardless of interval (tests / unload). */
extern "C" void wlua_flush_stats(void) {
    time_t saved = g_config_inter_last_time;
    int saved_iv = g_config_inter_time;
    g_config_inter_time = 0;
    g_config_inter_last_time = 0;
    check_inter(nullptr);
    g_config_inter_time = saved_iv;
    g_config_inter_last_time = saved;
}

/*
 * Stop logging and disable feature counters so remaining hooked calls are
 * cheap passthroughs. Does not restore target instructions; start.sh unload
 * must setfuncp + dlclose separately.
 */
extern "C" void wlua_prepare_unload(void) {
    if (g_wlua_enabled) {
        wlua_flush_stats();
    }
    g_logging_enabled = 0;
    g_wlua_enabled = 0;
    g_config_map_check = 0;
    g_config_map_getset = 0;
    g_config_gc = 0;
    g_config_string = 0;
}

extern "C" int wlua_is_enabled(void) {
    return g_wlua_enabled;
}

/* Test/diagnostics snapshot (pre-flush counters). */
extern "C" void wlua_debug_get_counters(int *get_n, int *set_n, int *fullgc, int *step,
                                       int *newobj, int *freeobj, int *str_alloc, int *str_cache) {
    if (get_n) *get_n = g_config_map_getset_get_num;
    if (set_n) *set_n = g_config_map_getset_set_num;
    if (fullgc) *fullgc = g_config_gc_fullgc_num;
    if (step) *step = g_config_gc_step_num;
    if (newobj) *newobj = g_config_gc_newobj_num;
    if (freeobj) *freeobj = g_config_gc_freeobj_num;
    if (str_alloc) *str_alloc = g_config_string_alloc;
    if (str_cache) *str_cache = g_config_string_alloc_cache;
}

/*
 * Hook entry points. Counting for get/set/GC/string/collision is done inside
 * the vendored lua/*.c implementations that these call into. Wrappers only
 * forward and occasionally flush periodic stats. Hot get path samples flush
 * so a get-only workload still emits interval logs without calling time() every
 * time.
 */
extern "C" void new_luaH_resize(lua_State *L, Table *t, unsigned int nasize, unsigned int nhsize) {
    if (g_wlua_enabled) {
        check_inter(L);
    }
    luaH_resize(L, t, nasize, nhsize);
}

extern "C" const TValue *new_luaH_get(Table *t, const TValue *key) {
    const TValue *ret = luaH_get(t, key);
    if (g_wlua_enabled && g_config_map_getset != 0) {
        /* Sampled flush: check_inter is cheap when the interval has not elapsed. */
        if ((g_config_map_getset_get_num & 0x3ff) == 0) {
            check_inter(nullptr);
        }
    }
    return ret;
}

extern "C" TValue *new_luaH_set(lua_State *L, Table *t, const TValue *key) {
    if (g_wlua_enabled) {
        check_inter(L);
    }
    return luaH_set(L, t, key);
}

extern "C" void new_luaC_fullgc(lua_State *L, int isemergency) {
    if (g_wlua_enabled) {
        check_inter(L);
    }
    luaC_fullgc(L, isemergency);
}

extern "C" void new_luaC_step(lua_State *L) {
    if (g_wlua_enabled) {
        check_inter(L);
    }
    luaC_step(L);
}

extern "C" GCObject *new_luaC_newobj(lua_State *L, int tt, size_t sz) {
    if (g_wlua_enabled) {
        check_inter(L);
    }
    return luaC_newobj(L, tt, sz);
}

extern "C" TString *new_luaS_new(lua_State *L, const char *str) {
    if (g_wlua_enabled) {
        check_inter(L);
    }
    return luaS_new(L, str);
}

extern "C" TString *new_luaS_newlstr(lua_State *L, const char *str, size_t l) {
    if (g_wlua_enabled) {
        check_inter(L);
    }
    return luaS_newlstr(L, str, l);
}
