/*
 * Metrics / hook-logic tests for wLua.
 * Links the same sources as libwlua.so and exercises instrumented Lua paths
 * without gdb attach or hookso injection into an external process.
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

extern "C" {
#include "lua/lua.hpp"
#include "lua/lauxlib.h"
#include "lua/lualib.h"
#include "lua/lobject.h"
#include "lua/lstate.h"
#include "lua/ltable.h"
#include "lua/lstring.h"
#include "lua/lgc.h"
}

extern "C" {
void config_msg_file_name(const char *s);
void config_inter_time(int n);
void config_map_check(int n);
void config_map_check_min_size(int n);
void config_map_check_scale(int n);
void config_map_getset(int n);
void config_gc(int n);
void config_string(int n);
void config_output_json(int n);
void wlua_flush_stats(void);
void wlua_prepare_unload(void);
int wlua_is_enabled(void);
void wlua_debug_get_counters(int *get_n, int *set_n, int *fullgc, int *step,
                             int *newobj, int *freeobj, int *str_alloc, int *str_cache);
void set_lua_nilobject(TValue *p);
const TValue *new_luaH_get(Table *t, const TValue *key);
TValue *new_luaH_set(lua_State *L, Table *t, const TValue *key);
void new_luaH_resize(lua_State *L, Table *t, unsigned int nasize, unsigned int nhsize);
void new_luaC_fullgc(lua_State *L, int isemergency);
TString *new_luaS_new(lua_State *L, const char *str);
TString *new_luaS_newlstr(lua_State *L, const char *str, size_t l);
extern int g_config_map_getset_get_num;
extern int g_config_map_getset_set_num;
extern int g_config_gc_fullgc_num;
extern int g_config_string_alloc;
extern int g_config_string_alloc_cache;
extern int g_config_string_alloc_short_reuse;
extern TValue *luaO_nilobject_p;
}

static int g_fails = 0;
static int g_passes = 0;

static void expect_true(const char *name, bool ok) {
    if (ok) {
        std::printf("PASS  %s\n", name);
        g_passes++;
    } else {
        std::printf("FAIL  %s\n", name);
        g_fails++;
    }
}

static std::string read_file(const char *path) {
    FILE *f = std::fopen(path, "r");
    if (!f) {
        return {};
    }
    std::string out;
    char buf[1024];
    while (std::fgets(buf, sizeof(buf), f)) {
        out += buf;
    }
    std::fclose(f);
    return out;
}

static void reset_feature_defaults() {
    config_map_check(1);
    config_map_check_min_size(8);
    config_map_check_scale(20);
    config_map_getset(1);
    config_gc(1);
    config_string(1);
    config_output_json(0);
    config_inter_time(60);
}

static int run_lua(lua_State *L, const char *code) {
    if (luaL_loadstring(L, code) != LUA_OK) {
        std::printf("lua load error: %s\n", lua_tostring(L, -1));
        return 1;
    }
    if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
        std::printf("lua runtime error: %s\n", lua_tostring(L, -1));
        return 1;
    }
    return 0;
}

int main() {
    char tmpl[] = "/tmp/wlua_metrics_XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) {
        std::perror("mkstemp");
        return 2;
    }
    close(fd);
    std::string log_path = std::string(tmpl) + ".log";
    unlink(tmpl);

    config_msg_file_name(log_path.c_str());
    reset_feature_defaults();

    lua_State *L = luaL_newstate();
    expect_true("luaL_newstate", L != nullptr);
    if (!L) {
        return 1;
    }
    luaL_openlibs(L);
    /* Point nilobject at this process's own nilobject (same as injection setup). */
    set_lua_nilobject(const_cast<TValue *>(luaO_nilobject));

    /* ---- get/set counters via instrumented luaH_get/set (string keys) ---- */
    g_config_map_getset_get_num = 0;
    g_config_map_getset_set_num = 0;
    expect_true("lua string-key sets",
                run_lua(L,
                        "local t={}\n"
                        "for i=1,50 do t['k'..i]=i end\n"
                        "local s=0\n"
                        "for i=1,50 do s=s+(t['k'..i] or 0) end\n"
                        "assert(s>0)\n") == 0);
    expect_true("get counter increased", g_config_map_getset_get_num > 0);
    expect_true("set counter increased", g_config_map_getset_set_num > 0);

    /* Direct new_* wrappers forward into instrumented implementations.
     * Disable interval flush so check_inter inside new_luaH_set does not reset counters. */
    config_inter_time(1000000);
    g_config_map_getset_get_num = 0;
    g_config_map_getset_set_num = 0;
    {
        lua_newtable(L);
        Table *tab = hvalue(L->top - 1);
        TValue key;
        setsvalue(L, &key, luaS_new(L, "direct"));
        TValue *slot = new_luaH_set(L, tab, &key);
        setivalue(slot, 42);
        int after_set_get = g_config_map_getset_get_num;
        expect_true("new_luaH_set counts set", g_config_map_getset_set_num >= 1);
        expect_true("new_luaH_set also hits get path", after_set_get >= 1);
        const TValue *got = new_luaH_get(tab, &key);
        expect_true("new_luaH_get sees value", ivalue(got) == 42);
        expect_true("new_luaH_get increments get", g_config_map_getset_get_num > after_set_get);
        lua_pop(L, 1);
    }
    config_inter_time(60);

    /* ---- feature switch off = no further get/set counting ---- */
    int snap_get = g_config_map_getset_get_num;
    config_map_getset(0);
    expect_true("getset disabled path still runs",
                run_lua(L, "local t={}; t['a']=1; assert(t['a']==1)") == 0);
    expect_true("getset disabled does not count", g_config_map_getset_get_num == snap_get);
    config_map_getset(1);

    /* ---- string stats ---- */
    g_config_string_alloc = 0;
    g_config_string_alloc_cache = 0;
    g_config_string_alloc_short_reuse = 0;
    const char *lit = "metrics-unique-string-xyz";
    TString *s1 = new_luaS_new(L, lit);
    TString *s2 = new_luaS_new(L, lit);
    expect_true("luaS_new returns string", s1 != nullptr && s2 != nullptr);
    expect_true("string alloc counted", g_config_string_alloc > 0);
    /* second call should hit strcache */
    expect_true("string cache counted", g_config_string_alloc_cache > 0);

    TString *short1 = new_luaS_newlstr(L, "ab", 2);
    TString *short2 = new_luaS_newlstr(L, "ab", 2);
    expect_true("short string reuse counted", g_config_string_alloc_short_reuse > 0 && short1 == short2);

    config_string(0);
    int alloc_snap = g_config_string_alloc;
    (void)new_luaS_new(L, "disabled-string-path");
    expect_true("string disabled does not count", g_config_string_alloc == alloc_snap);
    config_string(1);

    /* ---- GC stats ---- */
    g_config_gc_fullgc_num = 0;
    new_luaC_fullgc(L, 0);
    expect_true("fullgc counted via new_luaC_fullgc", g_config_gc_fullgc_num >= 1);
    config_gc(0);
    int fc = g_config_gc_fullgc_num;
    new_luaC_fullgc(L, 0);
    expect_true("gc disabled does not count fullgc", g_config_gc_fullgc_num == fc);
    config_gc(1);

    /* ---- hash collision detection (needs Lua CallInfo) ---- */
    unlink(log_path.c_str());
    config_msg_file_name(log_path.c_str());
    config_map_check(1);
    config_map_check_min_size(8);
    config_map_check_scale(1); /* very sensitive */
    config_output_json(0);
    /* Keys that collide heavily in Lua 5.3 (same pattern as test.lua). */
    expect_true(
        "collision workload runs",
        run_lua(L,
                "local function alloc_id(index)\n"
                "  return ((index & 0xffffffff) << 32) | 1\n"
                "end\n"
                "local dst={}\n"
                "local index=1\n"
                "for i=1,512 do\n"
                "  dst[alloc_id(index)] = i\n"
                "  index=index+1\n"
                "end\n") == 0);
    auto log1 = read_file(log_path.c_str());
    expect_true("collision alert logged", log1.find("table hash collision") != std::string::npos);

    /* ---- JSON output ---- */
    unlink(log_path.c_str());
    config_output_json(1);
    config_inter_time(0);
    g_config_map_getset_get_num = 3;
    g_config_map_getset_set_num = 4;
    g_config_gc_fullgc_num = 0;
    g_config_string_alloc = 0;
    /* Disable gc/string for a clean table_stats-only flush. */
    config_gc(0);
    config_string(0);
    wlua_flush_stats();
    auto logj = read_file(log_path.c_str());
    expect_true("json table_stats emitted", logj.find("\"type\":\"table_stats\"") != std::string::npos);
    expect_true("json contains get", logj.find("\"get\":") != std::string::npos);
    config_gc(1);
    config_string(1);
    config_output_json(0);
    config_inter_time(60);

    /* JSON collision event */
    unlink(log_path.c_str());
    config_output_json(1);
    config_map_check_min_size(8);
    config_map_check_scale(1);
    expect_true(
        "json collision workload",
        run_lua(L,
                "local function alloc_id(index)\n"
                "  return ((index & 0xffffffff) << 32) | 1\n"
                "end\n"
                "local dst={}\n"
                "local index=10000\n"
                "for i=1,256 do dst[alloc_id(index)]=i; index=index+1 end\n") == 0);
    auto logjc = read_file(log_path.c_str());
    expect_true("json hash_collision emitted", logjc.find("\"type\":\"hash_collision\"") != std::string::npos);
    config_output_json(0);

    /* ---- unload / prepare_unload ---- */
    expect_true("enabled before unload", wlua_is_enabled() == 1);
    wlua_prepare_unload();
    expect_true("disabled after prepare_unload", wlua_is_enabled() == 0);
    int g1 = g_config_map_getset_get_num;
    expect_true("passthrough after unload still works",
                run_lua(L, "local t={}; t['z']=9; assert(t['z']==9)") == 0);
    expect_true("counters frozen after unload", g_config_map_getset_get_num == g1);

    lua_close(L);
    unlink(log_path.c_str());

    std::printf("\nResults: %d passed, %d failed\n", g_passes, g_fails);
    return g_fails == 0 ? 0 : 1;
}
