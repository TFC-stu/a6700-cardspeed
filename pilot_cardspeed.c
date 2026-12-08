/*
 * pilot_cardspeed.so —— A6700 卡速准入限制解除（RAM 补丁）
 *
 * 原理：libmpr.so 的 RateCheck::GetMediaTransferRateInh（文件偏移 0x0E3F0C）
 * 是全库唯一的卡速判定入口。将入口 5 条指令（20 字节）替换为：
 *     *ok = 1; *inhBit = 0; return 0;
 * 使所有格式的卡速检查永远通过。补丁仅存在于内存，断电即失效；
 * 从 modules.json 移除本模块后下次开机完全恢复原厂行为。
 *
 * 补丁依据（FireHydrant bypass_sd_limit 研究，实机验证 V30 卡可录
 * XAVC S-I All-Intra）：
 *   0x0E3F0C: sub  sp, sp, #0x280          ; D10A03FF
 *   0x0E3F10: uxtb w0, w0                   ; 53001C00
 *   0x0E3F14: sub  w4, w0, #0x41            ; 51010404
 *   0x0E3F18: stp  x29, x30, [sp, #-0x40]!  ; A9BC7BFD
 *   0x0E3F1C: uxtb w4, w4                   ; 53001C84
 * 替换为：
 *   0x0E3F0C: mov  w4, #1        ; 52800024   *ok = 1
 *   0x0E3F10: strb w4, [x2]      ; 39000044
 *   0x0E3F14: str  wzr, [x3]     ; B900007F   *inhBit = 0
 *   0x0E3F18: mov  w0, #0        ; 52800000   return 0
 *   0x0E3F1C: ret                ; D65F03C0
 *
 * 安全设计：
 *   1. 写入前必须逐字节核对原厂 20 字节，不匹配立即拒绝（防固件错位）；
 *   2. 幂等：已打过补丁则跳过；
 *   3. 全程 freestanding，不依赖 libc（裸系统调用），无 ABI 兼容问题；
 *   4. 写后回读校验 + 指令/数据缓存刷新。
 *
 * 仅适用 Sony ILCE-6700 固件 2.00。风险自负：补丁生效后所有格式
 * 不再有卡速保护，卡速不足时录制会丢缓冲甚至 CP 死机（需拔电池）。
 */
#include "pilot.h"

/* ---- 基本类型 ---- */
typedef unsigned char      u8;
typedef unsigned int       u32;
typedef unsigned long long u64;
typedef long long          i64;
typedef unsigned long      usize;

#define CS_ABI_EXPECTED   2u
#define CS_MPR_FILE_OFF   0x0E3F0Cull
#define CS_PATCH_LEN      20u
#define CS_PAGE           0x1000ull

#define PROT_READ  1
#define PROT_WRITE 2
#define PROT_EXEC  4

#define AT_FDCWD  (-100)
#define SYS_openat   56
#define SYS_read     63
#define SYS_close    57
#define SYS_mprotect 226
#define SYS_nanosleep 101

/* 原厂 20 字节（小端机器码） */
static const u8 CS_STOCK[CS_PATCH_LEN] = {
    0xFF, 0x03, 0x0A, 0xD1,   /* sub  sp, sp, #0x280        */
    0x00, 0x1C, 0x00, 0x53,   /* uxtb w0, w0                */
    0x04, 0x04, 0x01, 0x51,   /* sub  w4, w0, #0x41         */
    0xFD, 0x7B, 0xBC, 0xA9,   /* stp  x29, x30, [sp,#-0x40]!*/
    0x84, 0x1C, 0x00, 0x53    /* uxtb w4, w4                */
};
/* 补丁 20 字节 */
static const u8 CS_PATCH[CS_PATCH_LEN] = {
    0x24, 0x00, 0x80, 0x52,   /* mov  w4, #1                */
    0x44, 0x00, 0x00, 0x39,   /* strb w4, [x2]   *ok = 1    */
    0x7F, 0x00, 0x00, 0xB9,   /* str  wzr, [x3]  *inhBit =0 */
    0x00, 0x00, 0x80, 0x52,   /* mov  w0, #0     return 0   */
    0xC0, 0x03, 0x5F, 0xD6    /* ret                        */
};

/* ---- 裸系统调用 ---- */
static inline i64 cs_sys5(i64 n, i64 a, i64 b, i64 c, i64 d, i64 e)
{
    register i64 x8 __asm__("x8") = n;
    register i64 x0 __asm__("x0") = a;
    register i64 x1 __asm__("x1") = b;
    register i64 x2 __asm__("x2") = c;
    register i64 x3 __asm__("x3") = d;
    register i64 x4 __asm__("x4") = e;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2),
                     "r"(x3), "r"(x4) : "memory");
    return x0;
}

static i64 cs_open(const char *path)
{
    return cs_sys5(SYS_openat, AT_FDCWD, (i64)(usize)path, 0 /*O_RDONLY*/,
                   0, 0);
}
static i64 cs_read(i64 fd, void *buf, usize len)
{
    return cs_sys5(SYS_read, fd, (i64)(usize)buf, (i64)len, 0, 0);
}
static i64 cs_close(i64 fd)
{
    return cs_sys5(SYS_close, fd, 0, 0, 0, 0);
}
static i64 cs_mprotect(void *addr, usize len, i64 prot)
{
    return cs_sys5(SYS_mprotect, (i64)(usize)addr, (i64)len, prot, 0, 0);
}
static void cs_sleep_ms(u32 ms)
{
    struct { i64 sec; i64 nsec; } ts;
    ts.sec = ms / 1000u;
    ts.nsec = (i64)(ms % 1000u) * 1000000ll;
    (void)cs_sys5(SYS_nanosleep, (i64)(usize)&ts, 0, 0, 0, 0);
}

/* ---- freestanding 内存/字符串助手 ---- */
static int cs_memeq(const void *a, const void *b, usize n)
{
    const u8 *x = (const u8 *)a, *y = (const u8 *)b;
    for (usize i = 0; i < n; ++i)
        if (x[i] != y[i]) return 0;
    return 1;
}
static void cs_memcpy(void *d, const void *s, usize n)
{
    u8 *dd = (u8 *)d;
    const u8 *ss = (const u8 *)s;
    for (usize i = 0; i < n; ++i) dd[i] = ss[i];
}
static usize cs_len(const char *s)
{
    usize n = 0;
    while (s[n]) ++n;
    return n;
}
static int cs_has(const char *hay, const char *needle)
{
    usize h = cs_len(hay), n = cs_len(needle);
    if (n > h) return 0;
    for (usize i = 0; i + n <= h; ++i) {
        usize k = 0;
        while (k < n && hay[i + k] == needle[k]) ++k;
        if (k == n) return 1;
    }
    return 0;
}
static int cs_hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static u64 cs_hex2u(const char *p, usize n)
{
    u64 v = 0;
    for (usize i = 0; i < n; ++i) {
        int d = cs_hexval(p[i]);
        if (d < 0) return v;
        v = (v << 4) | (u64)d;
    }
    return v;
}

/* ---- 缓存刷新：清 D 缓存 + 无效化 I 缓存 ---- */
static void cs_cache_flush(void *addr, usize len)
{
    u64 p = (u64)(usize)addr & ~63ull;
    u64 end = (u64)(usize)addr + len;
    __asm__ volatile("dsb sy" ::: "memory");
    while (p < end) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
        p += 64ull;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    p = (u64)(usize)addr & ~63ull;
    while (p < end) {
        __asm__ volatile("ic ivau, %0" :: "r"(p) : "memory");
        p += 64ull;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    __asm__ volatile("isb" ::: "memory");
}

/* ---- 日志 ---- */
static const PilotModuleLogApi *g_log;

static void cs_log(const char *msg)
{
    if (g_log && g_log->print) (void)g_log->print(g_log, msg);
}

static void cs_hex_byte(u8 b, char *out)
{
    static const char D[] = "0123456789ABCDEF";
    out[0] = D[(b >> 4) & 0xF];
    out[1] = D[b & 0xF];
}

static void cs_log_addr(const char *prefix, u64 addr)
{
    char buf[96];
    usize i = 0;
    while (prefix[i] && i < 60) { buf[i] = prefix[i]; ++i; }
    buf[i++] = '0'; buf[i++] = 'x';
    for (int s = 60; s >= 0; s -= 4) {
        u8 nib = (u8)((addr >> (u64)s) & 0xF);
        buf[i++] = "0123456789ABCDEF"[nib];
    }
    buf[i] = 0;
    cs_log(buf);
}

static void cs_log_cur(const char *prefix, const u8 *b, usize n)
{
    char buf[128];
    usize i = 0;
    while (prefix[i] && i < 48) { buf[i] = prefix[i]; ++i; }
    for (usize k = 0; k < n && i + 2 < sizeof(buf); ++k) {
        cs_hex_byte(b[k], &buf[i]);
        i += 2;
    }
    buf[i] = 0;
    cs_log(buf);
}

/* ---- 定位 libmpr.so 中目标地址 ----
 * 解析 /proc/self/maps，找包含 "libmpr.so" 且文件偏移范围覆盖
 * 0x0E3F0C 的映射，目标运行地址 = 映射起点 + (0x0E3F0C - 映射文件偏移)。
 * 不依赖固定 LOAD 布局，对齐方式变化也安全。
 */
static u64 cs_find_target(void)
{
    i64 fd = cs_open("/proc/self/maps");
    if (fd < 0) return 0;

    char buf[4096];
    char line[512];
    usize line_len = 0;
    u64 result = 0;

    for (;;) {
        i64 n = cs_read(fd, buf, sizeof(buf));
        if (n <= 0) break;
        for (i64 k = 0; k < n && !result; ++k) {
            char c = buf[k];
            if (c == '\n' || line_len == sizeof(line) - 1) {
                line[line_len] = 0;
                if (cs_has(line, "libmpr.so")) {
                    /* 格式: start-end perms off dev inode path */
                    u64 lo = cs_hex2u(line, 16);
                    const char *dash = line;
                    while (*dash && *dash != '-') ++dash;
                    if (*dash == '-') {
                        u64 hi = cs_hex2u(dash + 1, 16);
                        const char *sp = dash + 1;
                        /* 跳过 hi、perms（如 r-xp）后的偏移字段 */
                        while (*sp && *sp != ' ') ++sp;
                        while (*sp == ' ') ++sp;
                        while (*sp && *sp != ' ') ++sp;   /* perms */
                        while (*sp == ' ') ++sp;
                        u64 off = cs_hex2u(sp, 16);
                        if (hi > lo &&
                            CS_MPR_FILE_OFF >= off &&
                            CS_MPR_FILE_OFF < off + (hi - lo)) {
                            result = lo + (CS_MPR_FILE_OFF - off);
                        }
                    }
                }
                line_len = 0;
            } else if (c != '\r') {
                line[line_len++] = c;
            }
        }
        if (result) break;
    }
    cs_close(fd);
    return result;
}

/* ---- 模块入口 ---- */
__attribute__((visibility("default"), used))
PilotStatus pilot_module_init(const PilotApi *api)
{
    if (!api || api->abi_version != CS_ABI_EXPECTED) {
        cs_log("CSPEED abort: ABI mismatch");
        return PILOT_STATUS_UNSUPPORTED;
    }
    g_log = api->mlog;
    cs_log("CSPEED init: SD card speed gate bypass (RAM, firmware 2.00)");

    /* libmpr.so 可能尚未加载，最多等待 15 秒 */
    u64 target = 0;
    for (int tries = 0; tries < 60 && !target; ++tries) {
        target = cs_find_target();
        if (!target) cs_sleep_ms(250);
    }
    if (!target) {
        cs_log("CSPEED FAIL: libmpr.so mapping not found (giving up after 15s)");
        return PILOT_STATUS_NOT_FOUND;
    }
    cs_log_addr("CSPEED target=", target);

    /* 原厂字节核对：不匹配一律拒绝 */
    u8 cur[CS_PATCH_LEN];
    cs_memcpy(cur, (const void *)(usize)target, CS_PATCH_LEN);
    if (cs_memeq(cur, CS_PATCH, CS_PATCH_LEN)) {
        cs_log("CSPEED ALREADY_PATCHED (idempotent skip)");
        return PILOT_STATUS_OK;
    }
    if (!cs_memeq(cur, CS_STOCK, CS_PATCH_LEN)) {
        cs_log_cur("CSPEED REFUSED: unknown bytes, firmware mismatch? cur=", cur, CS_PATCH_LEN);
        return PILOT_STATUS_CONFLICT;
    }

    /* 写入：RWX -> memcpy -> 缓存刷新 -> RX -> 回读 */
    u64 page = target & ~(CS_PAGE - 1ull);
    usize span = (usize)(((target - page) + CS_PATCH_LEN + CS_PAGE - 1ull) &
                         ~(CS_PAGE - 1ull));
    if (cs_mprotect((void *)(usize)page, span,
                    PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        cs_log("CSPEED FAIL: mprotect RWX failed");
        return PILOT_STATUS_IO;
    }
    cs_memcpy((void *)(usize)target, CS_PATCH, CS_PATCH_LEN);
    cs_cache_flush((void *)(usize)target, CS_PATCH_LEN);
    if (cs_mprotect((void *)(usize)page, span,
                    PROT_READ | PROT_EXEC) != 0) {
        cs_log("CSPEED WARN: mprotect RX restore failed");
    }
    cs_memcpy(cur, (const void *)(usize)target, CS_PATCH_LEN);
    if (!cs_memeq(cur, CS_PATCH, CS_PATCH_LEN)) {
        cs_log("CSPEED FAIL: readback verify failed");
        return PILOT_STATUS_IO;
    }
    cs_log("CSPEED APPLY_OK: card speed gate disabled (RAM only, power-off reverts)");
    return PILOT_STATUS_OK;
}
