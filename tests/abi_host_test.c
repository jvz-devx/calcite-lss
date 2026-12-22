/* Standalone C mock calcite_v1 host that dlopen()s the real compiled
 * dist/liblss.so plugin, binds CalciteHostV1 (API 1.7), verifies on_load
 * registrations (13 lss:* channels, 3 permissions, /lsslod+/vsslod command,
 * 8 events, 2 periodic tasks, SQLite schema, default config), and drives a
 * full live LSS protocol v20 handshake + chunk request -> VoxelColumn S2C
 * round-trip through the native shared library.
 */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "calcite_v1.h"

#define SCOPE_REGION 1ULL
#define SCOPE_GLOBAL 2ULL
#define SCOPE_NET    4ULL

#define MAKE_CTX(scope, slot) (((uint64_t)(scope) << 56) | (uint64_t)(slot))
#define PLAYER_HANDLE  ((1ULL << 56) | 42ULL)
#define WORLD_HANDLE   ((3ULL << 56) | 1ULL)
#define CHUNK_HANDLE   ((4ULL << 56) | 7ULL)
#define SCRATCH_HANDLE ((8ULL << 56) | 99ULL)
#define CONN_HANDLE    ((9ULL << 56) | 55ULL)

typedef struct {
    char key[128];
    uint8_t* data;
    size_t len;
    int used;
} KVSlot;

typedef struct {
    char channel[64];
    uint8_t* payload;
    size_t len;
} SentPayload;

typedef struct {
    uint32_t target_kind;
    uint64_t key;
    uint32_t channel;
    uint8_t* payload;
    size_t len;
} QueuedMsg;

typedef struct {
    /* Current invocation input */
    uint8_t* input;
    size_t input_len;
    char active_net_channel[64];

    /* Pending oversized result buffer for take_result */
    uint8_t* pending_res;
    size_t pending_res_len;

    /* Registration counters */
    char channels[32][64];
    uint32_t channel_states[32];
    int channel_count;
    int perm_count;
    int cmd_count;
    int event_count;
    int task_count;
    int sql_count;
    uint64_t last_sql_op;
    uint32_t last_sql_cb;
    int config_default_written;
    char* config_toml;
    size_t config_toml_len;

    /* Session data store */
    KVSlot kv[32];

    /* Sent custom payloads & queued plugin messages */
    SentPayload sent[32];
    int sent_count;
    QueuedMsg msgs[32];
    int msg_count;

    /* Fake chunk NBT served via scratch buffer */
    uint8_t* chunk_nbt;
    size_t chunk_nbt_len;

    uint64_t next_id;
} MockHost;

static int32_t return_bytes(MockHost* m, const uint8_t* src, size_t len, uint8_t* out_ptr, size_t out_cap) {
    if (len <= out_cap) {
        if (len > 0) memcpy(out_ptr, src, len);
        return (int32_t)len;
    }
    free(m->pending_res);
    m->pending_res = (uint8_t*)malloc(len);
    assert(m->pending_res != NULL);
    memcpy(m->pending_res, src, len);
    m->pending_res_len = len;
    return (int32_t)len;
}

static int32_t mock_take_result(void* h, uint64_t ctx, uint8_t* out_ptr, size_t out_cap) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    assert(m->pending_res != NULL && m->pending_res_len <= out_cap);
    memcpy(out_ptr, m->pending_res, m->pending_res_len);
    int32_t n = (int32_t)m->pending_res_len;
    free(m->pending_res);
    m->pending_res = NULL;
    m->pending_res_len = 0;
    return n;
}

static int32_t mock_log(void* h, uint64_t ctx, uint32_t level, const uint8_t* ptr, size_t len) {
    (void)h; (void)ctx;
    printf("[plugin log lv=%u] %.*s\n", level, (int)len, (const char*)ptr);
    return 0;
}

static int32_t mock_invocation_input(void* h, uint64_t ctx, uint8_t* out_ptr, size_t out_cap) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    return return_bytes(m, m->input, m->input_len, out_ptr, out_cap);
}

static int32_t mock_server_now_millis(void* h, uint64_t ctx, int64_t* out) {
    (void)h; (void)ctx;
    *out = 1797930000000LL;
    return 0;
}

static int32_t mock_channel_register(void* h, uint64_t ctx, const uint8_t* ptr, size_t len, uint32_t states) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    assert(m->channel_count < 32 && len < 64);
    memcpy(m->channels[m->channel_count], ptr, len);
    m->channels[m->channel_count][len] = '\0';
    m->channel_states[m->channel_count] = states;
    m->channel_count++;
    return 0;
}

static int32_t mock_permission_register(void* h, uint64_t ctx, const uint8_t* ptr, size_t len, uint32_t granted_to) {
    (void)ctx; (void)ptr; (void)len; (void)granted_to;
    ((MockHost*)h)->perm_count++;
    return 0;
}

static int32_t mock_command_register(void* h, uint64_t ctx, const uint8_t* ptr, size_t len, uint64_t* out) {
    (void)ctx; (void)ptr; (void)len;
    MockHost* m = (MockHost*)h;
    m->cmd_count++;
    *out = (16ULL << 56) | (++m->next_id);
    return 0;
}

static int32_t mock_event_subscribe(void* h, uint64_t ctx, uint32_t event, uint32_t prio, uint64_t* out) {
    (void)ctx; (void)event; (void)prio;
    MockHost* m = (MockHost*)h;
    m->event_count++;
    *out = (14ULL << 56) | (++m->next_id);
    return 0;
}

static int32_t mock_task_schedule(void* h, uint64_t ctx, uint32_t owner, uint64_t key, uint32_t delay,
                                  uint32_t period, uint32_t cb, const uint8_t* cap_ptr, size_t cap_len, uint64_t* out) {
    (void)ctx; (void)owner; (void)key; (void)delay; (void)period; (void)cb; (void)cap_ptr; (void)cap_len;
    MockHost* m = (MockHost*)h;
    m->task_count++;
    *out = (7ULL << 56) | (++m->next_id);
    return 0;
}

static int32_t mock_config_write_default(void* h, uint64_t ctx, const uint8_t* ptr, size_t len) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    m->config_default_written++;
    free(m->config_toml);
    m->config_toml = (char*)malloc(len + 1);
    memcpy(m->config_toml, ptr, len);
    m->config_toml[len] = '\0';
    m->config_toml_len = len;
    return 0;
}

static int32_t mock_config_read(void* h, uint64_t ctx, uint8_t* out_ptr, size_t out_cap) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    return return_bytes(m, (const uint8_t*)m->config_toml, m->config_toml_len, out_ptr, out_cap);
}

static int32_t mock_async_sql(void* h, uint64_t ctx, const uint8_t* sql_ptr, size_t sql_len,
                              const uint8_t* p_ptr, size_t p_len, uint32_t cb, uint64_t* out) {
    (void)ctx; (void)p_ptr; (void)p_len;
    MockHost* m = (MockHost*)h;
    printf("[mock sql #%d] %.*s\n", m->sql_count + 1, (int)(sql_len > 90 ? 90 : sql_len), (const char*)sql_ptr);
    m->sql_count++;
    *out = (12ULL << 56) | (++m->next_id);
    m->last_sql_op = *out;
    m->last_sql_cb = cb;
    return 0;
}

static int32_t mock_async_result(void* h, uint64_t ctx, uint64_t op, uint8_t* out_ptr, size_t out_cap) {
    (void)ctx; (void)op;
    /* Empty successful SQL IoResult network-NBT: { ok: 1b } */
    static const uint8_t empty_ok_nbt[] = { 0x0A, 0x01, 0x00, 0x02, 'o', 'k', 0x01, 0x00 };
    return return_bytes((MockHost*)h, empty_ok_nbt, sizeof(empty_ok_nbt), out_ptr, out_cap);
}

static int32_t mock_server_players(void* h, uint64_t ctx, uint8_t* out_ptr, size_t out_cap) {
    (void)ctx;
    uint8_t buf[88];
    memset(buf, 0, sizeof(buf));
    uint64_t p = PLAYER_HANDLE;
    uint64_t w = WORLD_HANDLE;
    uint32_t name_len = 4;
    memcpy(buf + 0, &p, 8);
    memcpy(buf + 8, &w, 8);
    memcpy(buf + 64, &name_len, 4);
    memcpy(buf + 68, "Test", 4);
    return return_bytes((MockHost*)h, buf, sizeof(buf), out_ptr, out_cap);
}

static int32_t mock_world_by_name(void* h, uint64_t ctx, const uint8_t* ptr, size_t len, uint64_t* out) {
    (void)h; (void)ctx; (void)ptr; (void)len;
    *out = WORLD_HANDLE;
    return 0;
}

static int32_t mock_custom_payload_channel(void* h, uint64_t ctx, uint8_t* out_ptr, size_t out_cap) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    return return_bytes(m, (const uint8_t*)m->active_net_channel, strlen(m->active_net_channel), out_ptr, out_cap);
}

static int32_t mock_connection_player(void* h, uint64_t ctx, uint64_t conn, uint64_t* out) {
    (void)h; (void)ctx; (void)conn;
    *out = PLAYER_HANDLE;
    return 0;
}

static int32_t mock_player_connection(void* h, uint64_t ctx, uint64_t player, uint64_t* out) {
    (void)h; (void)ctx;
    assert(player == PLAYER_HANDLE);
    *out = CONN_HANDLE;
    return 0;
}

static int32_t mock_player_location(void* h, uint64_t ctx, uint64_t player, uint8_t* out_ptr, size_t out_cap) {
    (void)ctx;
    assert(player == PLAYER_HANDLE);
    /* Layout Location (40 bytes LE): world:u64, x:f64, y:f64, z:f64, yaw:f32, pitch:f32 */
    uint8_t buf[40];
    uint64_t w = WORLD_HANDLE;
    double x = 8.0, y = 64.0, z = 8.0;
    float yaw = 0.0f, pitch = 0.0f;
    memcpy(buf + 0, &w, 8);
    memcpy(buf + 8, &x, 8);
    memcpy(buf + 16, &y, 8);
    memcpy(buf + 24, &z, 8);
    memcpy(buf + 32, &yaw, 4);
    memcpy(buf + 36, &pitch, 4);
    return return_bytes((MockHost*)h, buf, 40, out_ptr, out_cap);
}

static int32_t mock_world_name(void* h, uint64_t ctx, uint64_t world, uint8_t* out_ptr, size_t out_cap) {
    (void)ctx;
    assert(world == WORLD_HANDLE);
    const char* name = "minecraft:overworld";
    return return_bytes((MockHost*)h, (const uint8_t*)name, strlen(name), out_ptr, out_cap);
}

static int32_t mock_message_send(void* h, uint64_t ctx, uint32_t target, uint64_t key, uint32_t channel,
                                 const uint8_t* ptr, size_t len, uint32_t flags) {
    (void)ctx; (void)flags;
    MockHost* m = (MockHost*)h;
    assert(m->msg_count < 32);
    QueuedMsg* q = &m->msgs[m->msg_count++];
    q->target_kind = target;
    q->key = key;
    q->channel = channel;
    q->payload = (uint8_t*)malloc(len);
    memcpy(q->payload, ptr, len);
    q->len = len;
    return 0;
}

static int32_t mock_custom_payload_send(void* h, uint64_t ctx, uint64_t conn, const uint8_t* ch_ptr, size_t ch_len,
                                        const uint8_t* p_ptr, size_t p_len) {
    (void)ctx;
    assert(conn == CONN_HANDLE);
    MockHost* m = (MockHost*)h;
    assert(m->sent_count < 32 && ch_len < 64);
    SentPayload* s = &m->sent[m->sent_count++];
    memcpy(s->channel, ch_ptr, ch_len);
    s->channel[ch_len] = '\0';
    s->payload = (uint8_t*)malloc(p_len);
    if (p_len > 0) memcpy(s->payload, p_ptr, p_len);
    s->len = p_len;
    printf("[mock S2C] channel=%s len=%zu\n", s->channel, p_len);
    return 0;
}

static int32_t mock_data_read(void* h, uint64_t ctx, uint32_t owner, uint64_t key, uint32_t lifetime,
                              const uint8_t* name_ptr, size_t name_len, uint8_t* out_ptr, size_t out_cap) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    char kbuf[128];
    snprintf(kbuf, sizeof(kbuf), "%u:%llu:%u:%.*s", owner, (unsigned long long)key, lifetime, (int)name_len, (const char*)name_ptr);
    for (int i = 0; i < 32; i++) {
        if (m->kv[i].used && strcmp(m->kv[i].key, kbuf) == 0) {
            return return_bytes(m, m->kv[i].data, m->kv[i].len, out_ptr, out_cap);
        }
    }
    return 0; /* empty = no record yet */
}

static int32_t mock_data_write(void* h, uint64_t ctx, uint32_t owner, uint64_t key, uint32_t lifetime,
                               const uint8_t* name_ptr, size_t name_len, const uint8_t* nbt_ptr, size_t nbt_len) {
    (void)ctx;
    MockHost* m = (MockHost*)h;
    char kbuf[128];
    snprintf(kbuf, sizeof(kbuf), "%u:%llu:%u:%.*s", owner, (unsigned long long)key, lifetime, (int)name_len, (const char*)name_ptr);
    int slot = -1;
    for (int i = 0; i < 32; i++) {
        if (m->kv[i].used && strcmp(m->kv[i].key, kbuf) == 0) { slot = i; break; }
        if (!m->kv[i].used && slot < 0) slot = i;
    }
    assert(slot >= 0);
    strcpy(m->kv[slot].key, kbuf);
    free(m->kv[slot].data);
    m->kv[slot].data = (uint8_t*)malloc(nbt_len);
    if (nbt_len > 0) memcpy(m->kv[slot].data, nbt_ptr, nbt_len);
    m->kv[slot].len = nbt_len;
    m->kv[slot].used = 1;
    return 0;
}

static int32_t mock_chunk_at(void* h, uint64_t ctx, uint64_t world, int32_t cx, int32_t cz, uint64_t* out) {
    (void)h; (void)ctx;
    if (world == WORLD_HANDLE && cx == 0 && cz == 0) {
        *out = CHUNK_HANDLE;
        return 0;
    }
    return -9; /* STATUS_NOT_FOUND */
}

static int32_t mock_chunk_nbt_read(void* h, uint64_t ctx, uint64_t chunk, uint64_t* out) {
    (void)h; (void)ctx;
    assert(chunk == CHUNK_HANDLE);
    *out = SCRATCH_HANDLE;
    return 0;
}

static int32_t mock_scratch_read(void* h, uint64_t ctx, uint64_t buf, uint64_t off, uint32_t len, uint8_t* out_ptr, size_t out_cap) {
    (void)ctx;
    assert(buf == SCRATCH_HANDLE);
    MockHost* m = (MockHost*)h;
    if (off >= m->chunk_nbt_len) return 0;
    size_t avail = m->chunk_nbt_len - (size_t)off;
    size_t take = avail < (size_t)len ? avail : (size_t)len;
    return return_bytes(m, m->chunk_nbt + off, take, out_ptr, out_cap);
}

static int32_t mock_scratch_free(void* h, uint64_t ctx, uint64_t buf) {
    (void)h; (void)ctx;
    assert(buf == SCRATCH_HANDLE);
    return 0;
}

/* Build a minimal valid file-format Anvil chunk NBT:
 * { status: "minecraft:full", xPos: 0, zPos: 0, sections: [
 *   { Y: 0b, block_states: { palette: [{ Name: "minecraft:stone" }] },
 *     biomes: { palette: ["minecraft:plains"] } }
 * ] }
 */
static void nbt_u8(uint8_t** p, uint8_t v) { *(*p)++ = v; }
static void nbt_u16(uint8_t** p, uint16_t v) { *(*p)++ = (uint8_t)(v >> 8); *(*p)++ = (uint8_t)(v & 0xFF); }
static void nbt_i32(uint8_t** p, int32_t v) {
    *(*p)++ = (uint8_t)((uint32_t)v >> 24); *(*p)++ = (uint8_t)((uint32_t)v >> 16);
    *(*p)++ = (uint8_t)((uint32_t)v >> 8);  *(*p)++ = (uint8_t)((uint32_t)v & 0xFF);
}
static void nbt_str(uint8_t** p, const char* s) {
    uint16_t l = (uint16_t)strlen(s);
    nbt_u16(p, l);
    memcpy(*p, s, l);
    *p += l;
}

static size_t build_sample_chunk_nbt(uint8_t* buf) {
    uint8_t* p = buf;
    /* Root named compound "" */
    nbt_u8(&p, 10); nbt_u16(&p, 0);
    /* status: "minecraft:full" */
    nbt_u8(&p, 8); nbt_str(&p, "status"); nbt_str(&p, "minecraft:full");
    /* xPos: 0, zPos: 0 */
    nbt_u8(&p, 3); nbt_str(&p, "xPos"); nbt_i32(&p, 0);
    nbt_u8(&p, 3); nbt_str(&p, "zPos"); nbt_i32(&p, 0);
    /* sections: List<Compound>(1) */
    nbt_u8(&p, 9); nbt_str(&p, "sections"); nbt_u8(&p, 10); nbt_i32(&p, 1);
      /* section 0: Y=0 */
      nbt_u8(&p, 1); nbt_str(&p, "Y"); nbt_u8(&p, 0);
      /* block_states: { palette: [{ Name: "minecraft:stone" }] } */
      nbt_u8(&p, 10); nbt_str(&p, "block_states");
        nbt_u8(&p, 9); nbt_str(&p, "palette"); nbt_u8(&p, 10); nbt_i32(&p, 1);
          nbt_u8(&p, 8); nbt_str(&p, "Name"); nbt_str(&p, "minecraft:stone");
          nbt_u8(&p, 0);
      nbt_u8(&p, 0);
      /* biomes: { palette: ["minecraft:plains"] } */
      nbt_u8(&p, 10); nbt_str(&p, "biomes");
        nbt_u8(&p, 9); nbt_str(&p, "palette"); nbt_u8(&p, 8); nbt_i32(&p, 1);
          nbt_str(&p, "minecraft:plains");
      nbt_u8(&p, 0);
      nbt_u8(&p, 0); /* end section 0 */
    nbt_u8(&p, 0); /* end root */
    return (size_t)(p - buf);
}

int main(void) {
    void* lib = dlopen("./dist/liblss.so", RTLD_NOW);
    if (!lib) {
        fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return 1;
    }

    typedef const void* (*info_fn)(void);
    typedef void (*void_fn)(void);
    typedef uint32_t (*abi_fn)(void);
    typedef uint32_t (*bind_fn)(const CalciteHostV1*);
    typedef int32_t (*load_fn)(uint64_t);
    typedef int32_t (*call_fn)(uint64_t, uint32_t, uint64_t, uint32_t);

    info_fn plugin_info = (info_fn)dlsym(lib, "calx_plugin_info");
    void_fn calx_init = (void_fn)dlsym(lib, "calx_init");
    void_fn calx_shutdown = (void_fn)dlsym(lib, "calx_shutdown");
    abi_fn plugin_abi = (abi_fn)dlsym(lib, "calcite_v1_plugin_abi");
    bind_fn plugin_bind = (bind_fn)dlsym(lib, "calcite_v1_bind");
    load_fn on_load = (load_fn)dlsym(lib, "calcite_v1_on_load");
    load_fn on_unload = (load_fn)dlsym(lib, "calcite_v1_on_unload");
    call_fn on_call = (call_fn)dlsym(lib, "calcite_v1_on_call");
    assert(plugin_info && calx_init && calx_shutdown && plugin_abi && plugin_bind && on_load && on_unload && on_call);

    assert(plugin_info() != NULL);
    calx_init();

    uint32_t abi_ver = plugin_abi();
    printf("calcite_v1_plugin_abi = 0x%08x (major=%u minor=%u)\n", abi_ver, abi_ver >> 16, abi_ver & 0xFFFF);
    assert((abi_ver >> 16) == 1);

    MockHost mock;
    memset(&mock, 0, sizeof(mock));
    uint8_t nbt_buf[512];
    mock.chunk_nbt = nbt_buf;
    mock.chunk_nbt_len = build_sample_chunk_nbt(nbt_buf);

    CalciteHostV1 host;
    memset(&host, 0, sizeof(host));
    host.abi_major = 1;
    host.abi_minor = 7;
    host.fn_count = CALCITE_V1_FN_COUNT;
    host.struct_size = sizeof(CalciteHostV1);
    host.features = 0xFFFULL;
    host.host = &mock;
    host.log = mock_log;
    host.invocation_input = mock_invocation_input;
    host.take_result = mock_take_result;
    host.scratch_read = mock_scratch_read;
    host.scratch_free = mock_scratch_free;
    host.server_now_millis = mock_server_now_millis;
    host.server_players = mock_server_players;
    host.player_location = mock_player_location;
    host.player_connection = mock_player_connection;
    host.world_name = mock_world_name;
    host.world_by_name = mock_world_by_name;
    host.chunk_at = mock_chunk_at;
    host.chunk_nbt_read = mock_chunk_nbt_read;
    host.event_subscribe = mock_event_subscribe;
    host.command_register = mock_command_register;
    host.permission_register = mock_permission_register;
    host.data_read = mock_data_read;
    host.data_write = mock_data_write;
    host.config_read = mock_config_read;
    host.config_write_default = mock_config_write_default;
    host.task_schedule = mock_task_schedule;
    host.message_send = mock_message_send;
    host.async_sql = mock_async_sql;
    host.async_result = mock_async_result;
    host.channel_register = mock_channel_register;
    host.custom_payload_send = mock_custom_payload_send;
    host.connection_player = mock_connection_player;
    host.custom_payload_channel = mock_custom_payload_channel;

    uint32_t bound = plugin_bind(&host);
    assert((bound >> 16) == 1);

    /* 1. on_load */
    uint64_t global_load_ctx = MAKE_CTX(SCOPE_GLOBAL, 1) | (1ULL << 60);
    int32_t st = on_load(global_load_ctx);
    assert(st == 0);
    printf("on_load OK: channels=%d perms=%d cmds=%d events=%d tasks=%d sql=%d config_default=%d\n",
           mock.channel_count, mock.perm_count, mock.cmd_count, mock.event_count,
           mock.task_count, mock.sql_count, mock.config_default_written);
    assert(mock.channel_count == 13);
    assert(mock.perm_count == 3);
    assert(mock.cmd_count == 2);
    assert(mock.event_count == 9);
    assert(mock.task_count == 3);
    assert(mock.sql_count == 1);
    assert(mock.config_default_written >= 1);

    /* 2. C2S Handshake (v20, caps = VOXEL | ZSTD | MAP_POLICY = 11) in NetCtx */
    uint8_t hs_bytes[2] = { 20, 11 };
    mock.input = hs_bytes;
    mock.input_len = 2;
    strcpy(mock.active_net_channel, "lss:handshake_c2s");
    st = on_call(MAKE_CTX(SCOPE_NET, 2), 3 /* CALL_KIND_MESSAGE */, 1, 2);
    assert(st == 0);
    assert(mock.msg_count == 1);

    /* Deliver queued NetPayloadMsg to RegionCtx */
    mock.input = mock.msgs[0].payload;
    mock.input_len = mock.msgs[0].len;
    st = on_call(MAKE_CTX(SCOPE_REGION, 3), 3 /* CALL_KIND_MESSAGE */, mock.msgs[0].channel, (uint32_t)mock.input_len);
    assert(st == 0);
    assert(mock.sent_count == 1);
    assert(strcmp(mock.sent[0].channel, "lss:session_config") == 0);
    /* Exact LSS v20 SessionConfig wire bytes:
     * proto=20 (0x14), enabled=1 (0x01), dist=512 (0x80 0x04), gen=1 (0x01),
     * serverDataVersion=5141 (0x95 0x28), sessionFlags=0 (0x00) */
    const uint8_t expected_cfg[8] = { 0x14, 0x01, 0x80, 0x04, 0x01, 0x95, 0x28, 0x00 };
    assert(mock.sent[0].len == 8);
    assert(memcmp(mock.sent[0].payload, expected_cfg, 8) == 0);
    printf("Verified exact 8-byte lss:session_config frame!\n");

    /* 3. C2S BatchChunkRequest for chunk (0, 0), ts=0 */
    uint8_t req_bytes[17];
    memset(req_bytes, 0, sizeof(req_bytes));
    req_bytes[0] = 1; /* count = 1, packedPos = (0, 0), clientTs = 0 */
    mock.input = req_bytes;
    mock.input_len = 17;
    strcpy(mock.active_net_channel, "lss:batch_chunk_req");
    st = on_call(MAKE_CTX(SCOPE_NET, 4), 3, 2, 17);
    assert(st == 0);
    assert(mock.msg_count == 2);

    /* Deliver batch request to RegionCtx -> SQLite-first SELECT lookup */
    mock.input = mock.msgs[1].payload;
    mock.input_len = mock.msgs[1].len;
    st = on_call(MAKE_CTX(SCOPE_REGION, 5), 3, mock.msgs[1].channel, (uint32_t)mock.input_len);
    assert(st == 0);
    assert(mock.sql_count == 2); /* schema + SELECT lookup */

    /* Deliver empty SQL lookup result (CALL_KIND_ASYNC=6) -> falls back to in-memory chunk (0,0) + batched INSERT */
    uint8_t op_le[8];
    memcpy(op_le, &mock.last_sql_op, 8);
    mock.input = op_le;
    mock.input_len = 8;
    st = on_call(MAKE_CTX(SCOPE_REGION, 6), 6 /* CALL_KIND_ASYNC */, mock.last_sql_cb, 8);
    assert(st == 0);
    assert(mock.sent_count == 2);
    assert(strcmp(mock.sent[1].channel, "lss:voxel_column") == 0);
    assert(mock.sent[1].len > 30);
    /* Verify batched SQLite lod_columns upsert was issued after SQLite miss */
    assert(mock.sql_count == 3);
    printf("Verified SQLite-first lookup -> in-memory fallback lss:voxel_column (%zu bytes) + batched SQLite upsert!\n", mock.sent[1].len);

    /* 4. Unload */
    st = on_unload(MAKE_CTX(SCOPE_GLOBAL, 7));
    assert(st == 0);

    calx_shutdown();
    dlclose(lib);
    printf("calcite-lss abi_host_test: ALL PASSED\n");
    return 0;
}
