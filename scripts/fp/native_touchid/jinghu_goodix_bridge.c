// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * jinghu_goodix_bridge.c — Native Touch ID hardware bridge for Xiaomi Pad 7 Ultra
 *                          (jinghu / XRING O1 / Goodix 3956 DUBAI_B via MiTEE FF-A).
 *
 * Implements the sheng_fpc_bridge.h interface consumed by jinghu-biometricd
 * (/usr/libexec/biometrickitd) on top of JinghuFingerprint's root-only sysctls:
 *   - kern.jinghu_fp_ta_data    (GF_TA binary staging)
 *   - kern.jinghu_fp_fs_blob    (REE_FS persistence <-> /var/db/jinghu-fp/reefs.bin)
 *   - kern.jinghu_fp_invoke     (MiTEE GF_TA async command bridge)
 *   - kern.jinghu_fp_irq        (GPIO_005 live IRQ level)
 *   - kern.jinghu_fp_ctrl       (sensor power / reset / session open)
 *   - kern.jinghu_fp_bio_unlock (synchronous AKS BioUnlocked arm)
 *   - kern.jinghu_fp_acm_match  (MinimalAppleACM Touch ID credential attach)
 */

#include "sheng_fpc_bridge.h"

#include <CommonCrypto/CommonHMAC.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#define JINGHU_FP_DB_DIR     "/var/db/jinghu-fp"
#define JINGHU_FP_REEFS_PATH "/var/db/jinghu-fp/reefs.bin"
#define JINGHU_FP_LOCK_PATH  "/var/db/jinghu-fp/.lock"
#define JINGHU_FP_INIT_STAMP "/var/db/jinghu-fp/init_boot_uuid"
#define JINGHU_FP_GROUP      1u

#define MODEL_TOTAL_SIZE     0x2490FCu
#define MODEL_CHUNK_SIZE     0x7CF9Cu
#define MODEL_LAST_SIZE      0x5528Cu
#define MODEL_PKT_SIZE       0x7D008u
#define IRQ_BUF_SIZE         53336u

enum {
    JINGHU_MODE_IDLE = 0,
    JINGHU_MODE_ENROLL = 1,
    JINGHU_MODE_IDENTIFY = 2,
};

struct __attribute__((packed)) FpInvokeReqHdr {
    uint32_t cmd_id;
    uint32_t param_types;
    uint32_t val_a;
    uint32_t val_b;
    uint32_t buf_len;
    uint32_t reserved;
};

struct __attribute__((packed)) FpInvokeRspHdr {
    uint32_t done;
    int32_t  rc;
    uint32_t tee_ret;
    uint32_t origin;
    uint32_t val_a;
    uint32_t val_b;
    uint32_t buf_len;
    uint32_t seq;
};

typedef struct {
    int mode;
    int need_rearm;
    int finger_seen_down;
    int finger_seen_lift;
    int has_pending;
    uint32_t last_vb;
    uint32_t last_grp;
    uint32_t last_fid;
    uint16_t last_rem;
    uint8_t  last_upd;
    _Atomic int cancel_req;
    uint8_t *irq_buf;
} JinghuGoodixState;

static JinghuGoodixState gState;

static inline uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t rd_le64(const uint8_t *p)
{
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

static inline void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void wr_le64(uint8_t *p, uint64_t v)
{
    wr_le32(p, (uint32_t)(v & 0xFFFFFFFFULL));
    wr_le32(p + 4, (uint32_t)(v >> 32));
}

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static uint8_t *read_file_all(const char *path, size_t *out_len)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 32 * 1024 * 1024) {
        close(fd);
        return NULL;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)st.st_size);
    if (!buf) {
        close(fd);
        return NULL;
    }
    size_t got = 0;
    while (got < (size_t)st.st_size) {
        ssize_t n = read(fd, buf + got, (size_t)st.st_size - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            free(buf);
            close(fd);
            return NULL;
        }
        got += (size_t)n;
    }
    close(fd);
    *out_len = got;
    return buf;
}

static const char *resolve_asset(const char *name, char *buf, size_t cap)
{
    snprintf(buf, cap, "%s/%s", JINGHU_FP_DB_DIR, name);
    if (access(buf, R_OK) == 0) return buf;
    snprintf(buf, cap, "/Users/unixnu/%s", name);
    if (access(buf, R_OK) == 0) return buf;
    return NULL;
}

static int sysctl_set_int(const char *name, int val)
{
    return sysctlbyname(name, NULL, NULL, &val, sizeof(val));
}

static int sysctl_get_int(const char *name, int *out)
{
    size_t sz = sizeof(*out);
    return sysctlbyname(name, out, &sz, NULL, 0);
}

static int get_ta_info(uint32_t info[4])
{
    size_t sz = 16;
    memset(info, 0, 16);
    return sysctlbyname("kern.jinghu_fp_ta_data", info, &sz, NULL, 0);
}

static int get_boot_uuid(char *out, size_t cap)
{
    size_t sz = cap - 1;
    memset(out, 0, cap);
    if (sysctlbyname("kern.bootsessionuuid", out, &sz, NULL, 0) != 0) return -1;
    out[sz] = '\0';
    return 0;
}

static int is_boot_initialized(void)
{
    uint32_t info[4] = {0};
    if (get_ta_info(info) != 0 || info[3] == 0u) return 0;
    char cur[128] = {0}, saved[128] = {0};
    if (get_boot_uuid(cur, sizeof(cur)) != 0) return 0;
    FILE *f = fopen(JINGHU_FP_INIT_STAMP, "r");
    if (!f) return 0;
    size_t n = fread(saved, 1, sizeof(saved) - 1, f);
    fclose(f);
    saved[n] = '\0';
    while (n > 0 && (saved[n - 1] == '\n' || saved[n - 1] == '\r')) saved[--n] = '\0';
    return strcmp(cur, saved) == 0;
}

static void mark_boot_initialized(void)
{
    char cur[128] = {0};
    if (get_boot_uuid(cur, sizeof(cur)) != 0) return;
    mkdir(JINGHU_FP_DB_DIR, 0700);
    int fd = open(JINGHU_FP_INIT_STAMP, O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0) {
        (void)write(fd, cur, strlen(cur));
        close(fd);
    }
}

static int fs_load_blob(const char *path)
{
    const char *p = (path && path[0]) ? path : JINGHU_FP_REEFS_PATH;
    size_t len = 0;
    uint8_t *blob = read_file_all(p, &len);
    if (!blob) return 0;
    int rc = sysctlbyname("kern.jinghu_fp_fs_blob", NULL, NULL, blob, len);
    free(blob);
    return rc;
}

static int fs_save_blob(const char *path)
{
    const char *p = (path && path[0]) ? path : JINGHU_FP_REEFS_PATH;
    size_t need = 0;
    if (sysctlbyname("kern.jinghu_fp_fs_blob", NULL, &need, NULL, 0) != 0 || need < 16) {
        return -1;
    }
    size_t cap = need + 4096;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) return -1;
    size_t got = cap;
    if (sysctlbyname("kern.jinghu_fp_fs_blob", buf, &got, NULL, 0) != 0 || got < 16) {
        free(buf);
        return -1;
    }
    mkdir(JINGHU_FP_DB_DIR, 0700);
    char tmp[320];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", p, (int)getpid());
    int fd = open(tmp, O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        free(buf);
        return -1;
    }
    size_t written = 0;
    while (written < got) {
        ssize_t w = write(fd, buf + written, got - written);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) {
            close(fd);
            unlink(tmp);
            free(buf);
            return -1;
        }
        written += (size_t)w;
    }
    fsync(fd);
    close(fd);
    free(buf);
    if (rename(tmp, p) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static int upload_ta(void)
{
    char path[256];
    if (!resolve_asset("gf_ta.ta", path, sizeof(path))) return -1;
    size_t total = 0;
    uint8_t *data = read_file_all(path, &total);
    if (!data) return -1;
    uint8_t *pkt = (uint8_t *)malloc(65536 + 8);
    if (!pkt) {
        free(data);
        return -1;
    }
    for (size_t off = 0; off < total; off += 65536) {
        size_t take = (total - off < 65536) ? (total - off) : 65536;
        wr_le32(pkt + 0, (uint32_t)off);
        wr_le32(pkt + 4, (uint32_t)total);
        memcpy(pkt + 8, data + off, take);
        if (sysctlbyname("kern.jinghu_fp_ta_data", NULL, NULL, pkt, take + 8) != 0) {
            free(pkt);
            free(data);
            return -1;
        }
    }
    free(pkt);
    free(data);
    return 0;
}

static int gf_invoke(uint32_t sub_cmd, uint8_t *buf, uint32_t len, uint32_t cmd_id, uint32_t *out_val_b)
{
    size_t req_sz = sizeof(struct FpInvokeReqHdr) + len;
    uint8_t *req = (uint8_t *)malloc(req_sz);
    size_t rsp_cap = 524400;
    uint8_t *rsp = (uint8_t *)malloc(rsp_cap);
    if (!req || !rsp) {
        free(req);
        free(rsp);
        return -1;
    }
    struct FpInvokeReqHdr hdr = {
        .cmd_id = cmd_id,
        .param_types = 2u,
        .val_a = sub_cmd,
        .val_b = 0u,
        .buf_len = len,
        .reserved = 0u,
    };
    memcpy(req, &hdr, sizeof(hdr));
    if (len > 0 && buf) memcpy(req + sizeof(hdr), buf, len);

    if (sysctlbyname("kern.jinghu_fp_invoke", NULL, NULL, req, req_sz) != 0) {
        free(req);
        free(rsp);
        return -1;
    }

    int rc = -1;
    uint64_t deadline = mono_ms() + 15000ULL;
    while (mono_ms() < deadline) {
        usleep(1500);
        size_t got = rsp_cap;
        if (sysctlbyname("kern.jinghu_fp_invoke", rsp, &got, NULL, 0) != 0 ||
            got < sizeof(struct FpInvokeRspHdr)) {
            continue;
        }
        struct FpInvokeRspHdr rh;
        memcpy(&rh, rsp, sizeof(rh));
        if (rh.done) {
            if (out_val_b) *out_val_b = rh.val_b;
            uint32_t copy_n = (rh.buf_len < len) ? rh.buf_len : len;
            if (copy_n > 0 && buf && got >= sizeof(rh) + copy_n) {
                memcpy(buf, rsp + sizeof(rh), copy_n);
            }
            rc = (rh.rc == 0 && rh.tee_ret == 0) ? 0 : -1;
            break;
        }
    }
    free(req);
    free(rsp);
    return rc;
}

static int upload_model(const char *asset_name)
{
    char path[256];
    if (!resolve_asset(asset_name, path, sizeof(path))) return -1;
    size_t mlen = 0;
    uint8_t *mdata = read_file_all(path, &mlen);
    if (!mdata || mlen != MODEL_TOTAL_SIZE) {
        free(mdata);
        return -1;
    }
    uint8_t *pkt = (uint8_t *)calloc(1, MODEL_PKT_SIZE);
    if (!pkt) {
        free(mdata);
        return -1;
    }
    int ok = 0;
    for (uint32_t i = 0; i < 5u; ++i) {
        memset(pkt, 0, MODEL_PKT_SIZE);
        uint32_t off = i * MODEL_CHUNK_SIZE;
        uint32_t take = (i == 4u) ? MODEL_LAST_SIZE : MODEL_CHUNK_SIZE;
        memcpy(pkt + 0x60, mdata + off, take);
        pkt[0x7CFFC] = (uint8_t)i;
        wr_le32(pkt + 0x7D000, MODEL_TOTAL_SIZE);
        wr_le32(pkt + 0x7D004, 1111u);
        uint32_t vb = 0xFFFFFFFFu;
        if (gf_invoke(1113u, pkt, MODEL_PKT_SIZE, 1u, &vb) != 0 || vb != 0u) {
            ok = -1;
            break;
        }
    }
    free(pkt);
    free(mdata);
    return ok;
}

static int goodix_init(sheng_fpc_client *c, int force)
{
    if (!force && is_boot_initialized()) {
        if (c) c->ready = 1;
        return 0;
    }

    (void)fs_load_blob(c ? c->db_path : JINGHU_FP_REEFS_PATH);
    uint32_t info[4] = {0};
    if (get_ta_info(info) != 0 || info[2] == 0u) {
        if (upload_ta() != 0) return -1;
    }
    sysctl_set_int("kern.jinghu_fp_ctrl", 2);
    usleep(150000);
    if (get_ta_info(info) != 0 || info[3] == 0u) {
        sysctl_set_int("kern.jinghu_fp_ctrl", 20);
        for (int i = 0; i < 100; ++i) {
            usleep(50000);
            if (get_ta_info(info) == 0 && info[3] != 0u) break;
        }
    }
    if (get_ta_info(info) != 0 || info[3] == 0u) return -1;

    uint32_t vb = 0;
    uint8_t det[528] = {0};
    det[0x208] = 4;
    if (gf_invoke(1000u, det, sizeof(det), 1u, &vb) != 0 || vb != 0u) {
        sysctl_set_int("kern.jinghu_fp_ctrl", 4);
        usleep(50000);
        memset(det, 0, sizeof(det));
        det[0x208] = 4;
        if (gf_invoke(1000u, det, sizeof(det), 1u, &vb) != 0 || vb != 0u) return -1;
    }

    uint8_t init_buf[344] = {0};
    if (gf_invoke(1001u, init_buf, sizeof(init_buf), 1u, &vb) != 0 || vb != 0u) return -1;
    if (upload_model("gf_model_asp.bin") != 0 || upload_model("gf_model_mistouch.bin") != 0) return -1;

    uint8_t fin_buf[104] = {0};
    if (gf_invoke(1005u, fin_buf, sizeof(fin_buf), 1u, &vb) != 0 || vb != 0u) return -1;

    uint8_t grp_buf[612] = {0};
    wr_le32(grp_buf + 0x60, JINGHU_FP_GROUP);
    const char *gp = "/data/vendor_de/0/fpdata";
    memcpy(grp_buf + 0x64, gp, strlen(gp));
    if (gf_invoke(1014u, grp_buf, sizeof(grp_buf), 1u, &vb) != 0 || vb != 0u) return -1;

    uint8_t scr_buf[104] = {0};
    (void)gf_invoke(1017u, scr_buf, sizeof(scr_buf), 1u, &vb);
    (void)fs_save_blob(c ? c->db_path : JINGHU_FP_REEFS_PATH);
    mark_boot_initialized();
    if (c) c->ready = 1;
    return 0;
}

static uint8_t *ensure_irq_buf(void)
{
    if (!gState.irq_buf) {
        gState.irq_buf = (uint8_t *)malloc(IRQ_BUF_SIZE);
    }
    return gState.irq_buf;
}

static int run_irq_chain(uint8_t *buf, uint32_t *out_vb)
{
    memset(buf, 0, IRQ_BUF_SIZE);
    wr_le32(buf + 0x8C, 1u);
    wr_le32(buf + 0x9C, 512u);
    wr_le32(buf + 0x2B9, 0x02000000u);
    uint32_t prev_step = 1u;
    uint32_t vb = 0;
    for (int turn = 0; turn < 6; ++turn) {
        if (gf_invoke(1016u, buf, IRQ_BUF_SIZE, 1u, &vb) != 0) {
            if (out_vb) *out_vb = vb;
            return -1;
        }
        if (out_vb) *out_vb = vb;
        if (vb != 0u) break;
        uint32_t next_step = rd_le32(buf + 0x8C);
        if ((next_step == 2u || next_step == 4u || next_step == 5u) && next_step != prev_step) {
            prev_step = next_step;
            continue;
        }
        break;
    }
    return 0;
}

static int rearm_authenticate(sheng_fpc_client *c)
{
    uint8_t cancel_buf[104] = {0};
    uint32_t vb = 0;
    (void)gf_invoke(1009u, cancel_buf, sizeof(cancel_buf), 1u, &vb);
    usleep(12000);

    uint8_t auth_buf[120] = {0};
    wr_le32(auth_buf + 0x60, JINGHU_FP_GROUP);
    wr_le64(auth_buf + 0x68, 0ULL);
    wr_le32(auth_buf + 0x70, 0xFFFFFFFFu);
    if (gf_invoke(1010u, auth_buf, sizeof(auth_buf), 1u, &vb) == 0 && vb == 0u) {
        gState.need_rearm = 0;
        gState.finger_seen_down = 0;
        gState.finger_seen_lift = 0;
        gState.has_pending = 0;
        return 0;
    }

    sysctl_set_int("kern.jinghu_fp_ctrl", 4);
    usleep(40000);
    if (goodix_init(c, 1) != 0) return -1;
    memset(auth_buf, 0, sizeof(auth_buf));
    wr_le32(auth_buf + 0x60, JINGHU_FP_GROUP);
    wr_le64(auth_buf + 0x68, 0ULL);
    wr_le32(auth_buf + 0x70, 0xFFFFFFFFu);
    if (gf_invoke(1010u, auth_buf, sizeof(auth_buf), 1u, &vb) == 0 && vb == 0u) {
        gState.need_rearm = 0;
        gState.finger_seen_down = 0;
        gState.finger_seen_lift = 0;
        gState.has_pending = 0;
        return 0;
    }
    return -1;
}

/* ==================== sheng_fpc_bridge.h API ==================== */

int sheng_fpc_open(sheng_fpc_client *c, const char *db_path)
{
    if (!c) return -1;
    memset(c, 0, sizeof(*c));
    c->fd = -1;
    c->lock_fd = -1;
    const char *p = (db_path && db_path[0]) ? db_path : JINGHU_FP_REEFS_PATH;
    snprintf(c->db_path, sizeof(c->db_path), "%s", p);

    /* Probe sysctl presence */
    int irq = 0;
    if (sysctl_get_int("kern.jinghu_fp_irq", &irq) != 0) {
        return -1;
    }
    c->fd = 1; /* Logical open sentinel (all transport uses sysctlbyname) */
    atomic_store(&gState.cancel_req, 0);
    gState.mode = JINGHU_MODE_IDLE;
    return 0;
}

void sheng_fpc_close(sheng_fpc_client *c)
{
    if (!c) return;
    sheng_fpc_unlock(c);
    c->fd = -1;
    c->ready = 0;
}

int sheng_fpc_lock(sheng_fpc_client *c)
{
    if (!c || c->fd < 0) return -1;
    if (c->lock_fd >= 0) return 0;
    mkdir(JINGHU_FP_DB_DIR, 0700);
    int fd = open(JINGHU_FP_LOCK_PATH, O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return -1;
    }
    c->lock_fd = fd;
    return 0;
}

void sheng_fpc_unlock(sheng_fpc_client *c)
{
    if (!c || c->lock_fd < 0) return;
    (void)flock(c->lock_fd, LOCK_UN);
    close(c->lock_fd);
    c->lock_fd = -1;
}

int sheng_fpc_prepare_sensor(sheng_fpc_client *c)
{
    return goodix_init(c, 0);
}

int sheng_fpc_ensure_ready(sheng_fpc_client *c)
{
    return goodix_init(c, 0);
}

int sheng_fpc_cancel(sheng_fpc_client *c)
{
    (void)c;
    atomic_store(&gState.cancel_req, 1);
    if (gState.mode != JINGHU_MODE_IDLE) {
        uint8_t cancel_buf[104] = {0};
        uint32_t vb = 0;
        (void)gf_invoke(1009u, cancel_buf, sizeof(cancel_buf), 1u, &vb);
        gState.mode = JINGHU_MODE_IDLE;
        gState.need_rearm = 0;
        gState.has_pending = 0;
    }
    return 0;
}

int sheng_fpc_prepare_enroll(sheng_fpc_client *c, int32_t *ta_status)
{
    if (ta_status) *ta_status = -1;
    if (goodix_init(c, 0) != 0) return -1;

    atomic_store(&gState.cancel_req, 0);
    gState.has_pending = 0;
    gState.finger_seen_down = 0;
    gState.finger_seen_lift = 0;

    uint8_t cancel_buf[104] = {0};
    uint32_t vb = 0;
    (void)gf_invoke(1009u, cancel_buf, sizeof(cancel_buf), 1u, &vb);

    uint8_t pre_buf[104] = {0};
    if (gf_invoke(1006u, pre_buf, sizeof(pre_buf), 1u, &vb) != 0 || vb != 0u) {
        if (ta_status) *ta_status = (int32_t)vb;
        return -1;
    }
    uint64_t chal = rd_le64(pre_buf + 0x60);

    uint8_t enr_buf[176] = {0};
    wr_le32(enr_buf + 0x60, JINGHU_FP_GROUP);
    uint8_t tok[69] = {0};
    tok[0] = 0;
    wr_le64(tok + 1, chal);
    wr_le64(tok + 9, JINGHU_FP_GROUP);
    uint8_t zero_key[32] = {0};
    CCHmac(kCCHmacAlgSHA256, zero_key, sizeof(zero_key), tok, 37, tok + 37);
    memcpy(enr_buf + 0x6A, tok, sizeof(tok));

    if (gf_invoke(1007u, enr_buf, sizeof(enr_buf), 1u, &vb) != 0 || vb != 0u) {
        if (ta_status) *ta_status = (int32_t)vb;
        return -1;
    }

    gState.mode = JINGHU_MODE_ENROLL;
    if (ta_status) *ta_status = 0;
    return 0;
}

int sheng_fpc_wait_finger_ex(sheng_fpc_client *c, unsigned timeout_ms, unsigned poll_ms,
                             sheng_fpc_cancel_cb cancelled, void *cancel_ctx,
                             int32_t *ta_status)
{
    if (!c || c->fd < 0) return -1;
    if (ta_status) *ta_status = 0;
    atomic_store(&gState.cancel_req, 0);

    if (gState.mode == JINGHU_MODE_IDENTIFY && gState.need_rearm) {
        if (rearm_authenticate(c) != 0) return -1;
    }

    unsigned step_ms = (poll_ms >= 5u && poll_ms <= 500u) ? poll_ms : 15u;
    uint64_t deadline = mono_ms() + (uint64_t)timeout_ms;
    while (mono_ms() < deadline) {
        if (atomic_load(&gState.cancel_req)) return 1;
        if (cancelled && cancelled(cancel_ctx)) return 1;
        int irq = 0;
        if (sysctl_get_int("kern.jinghu_fp_irq", &irq) == 0 && irq == 1) {
            return 0;
        }
        usleep(step_ms * 1000u);
    }
    return 1;
}

int sheng_fpc_capture_image(sheng_fpc_client *c, int32_t *ta_status)
{
    if (!c || c->fd < 0) return -1;
    uint8_t *irq_buf = ensure_irq_buf();
    if (!irq_buf) return -1;

    uint64_t deadline = mono_ms() + 800ULL;
    while (mono_ms() < deadline) {
        if (atomic_load(&gState.cancel_req)) return 1;
        int irq = 0;
        if (sysctl_get_int("kern.jinghu_fp_irq", &irq) == 0 && irq == 1) {
            uint32_t vb = 0;
            if (run_irq_chain(irq_buf, &vb) != 0) {
                if (ta_status) *ta_status = -1;
                return -1;
            }
            uint32_t irq_type = rd_le32(irq_buf + 0x60);
            if (irq_type & 0x02u) gState.finger_seen_down = 1;
            if (irq_type & 0x04u) gState.finger_seen_lift = 1;
            if (irq_type & 0x80u) {
                gState.last_vb = vb;
                gState.last_grp = rd_le32(irq_buf + 0x74);
                gState.last_fid = rd_le32(irq_buf + 0x78);
                gState.last_rem = rd_le16(irq_buf + 0x7C);
                gState.last_upd = irq_buf[0x84];
                gState.has_pending = 1;
                if (gState.mode == JINGHU_MODE_IDENTIFY) {
                    gState.need_rearm = 1;
                }
                if (ta_status) *ta_status = (int32_t)vb;
                return 0;
            }
            if ((irq_type & 0x04u) && !(irq_type & 0x80u)) {
                /* Finger lifted before image capture completed */
                if (ta_status) *ta_status = -16;
                return 2;
            }
            usleep(6000);
        } else {
            usleep(5000);
        }
    }
    if (ta_status) *ta_status = -16;
    return 2;
}

int sheng_fpc_wait_touch_ex(sheng_fpc_client *c, unsigned timeout_ms, unsigned poll_ms,
                            sheng_fpc_cancel_cb cancelled, void *cancel_ctx,
                            int32_t *ta_status)
{
    int frc = sheng_fpc_wait_finger_ex(c, timeout_ms, poll_ms, cancelled, cancel_ctx, ta_status);
    if (frc != 0) return frc;
    if (cancelled && cancelled(cancel_ctx)) return 1;
    return sheng_fpc_capture_image(c, ta_status);
}

int sheng_fpc_wait_touch(sheng_fpc_client *c, unsigned timeout_ms, int32_t *ta_status)
{
    return sheng_fpc_wait_touch_ex(c, timeout_ms, 10u, NULL, NULL, ta_status);
}

int sheng_fpc_check_lost(sheng_fpc_client *c, int *lost, int32_t *ta_status)
{
    if (lost) *lost = 1;
    if (ta_status) *ta_status = 0;
    if (!c || c->fd < 0) return -1;

    if (gState.finger_seen_lift) {
        if (lost) *lost = 1;
        return 0;
    }

    int irq = 0;
    if (sysctl_get_int("kern.jinghu_fp_irq", &irq) == 0 && irq == 1) {
        uint8_t *irq_buf = ensure_irq_buf();
        if (irq_buf) {
            uint32_t vb = 0;
            if (run_irq_chain(irq_buf, &vb) == 0) {
                uint32_t irq_type = rd_le32(irq_buf + 0x60);
                if (irq_type & 0x04u) {
                    gState.finger_seen_lift = 1;
                    if (lost) *lost = 1;
                    return 0;
                }
            }
        }
        if (lost) *lost = 0;
        return 0;
    }
    /* IRQ line is quiet */
    if (lost) *lost = 1;
    return 0;
}

int sheng_fpc_wait_release(sheng_fpc_client *c, unsigned max_ms)
{
    if (!c || c->fd < 0) return 1;
    if (gState.finger_seen_lift) {
        gState.finger_seen_lift = 0;
        gState.finger_seen_down = 0;
        usleep(12000);
        return 0;
    }
    uint64_t deadline = mono_ms() + (uint64_t)max_ms;
    uint8_t *irq_buf = ensure_irq_buf();
    while (mono_ms() < deadline) {
        if (atomic_load(&gState.cancel_req)) return 0;
        int irq = 0;
        if (sysctl_get_int("kern.jinghu_fp_irq", &irq) == 0 && irq == 1) {
            if (irq_buf) {
                uint32_t vb = 0;
                if (run_irq_chain(irq_buf, &vb) == 0) {
                    uint32_t irq_type = rd_le32(irq_buf + 0x60);
                    if (irq_type & 0x04u) {
                        gState.finger_seen_lift = 0;
                        gState.finger_seen_down = 0;
                        usleep(12000);
                        return 0;
                    }
                }
            }
            usleep(12000);
        } else {
            usleep(25000);
            if (sysctl_get_int("kern.jinghu_fp_irq", &irq) == 0 && irq == 0) {
                gState.finger_seen_down = 0;
                return 0;
            }
        }
    }
    return 1;
}

int sheng_fpc_enroll_step(sheng_fpc_client *c, uint32_t *remaining, int32_t *ta_status)
{
    if (!c || c->fd < 0) return -1;
    if (!gState.has_pending) {
        if (remaining) *remaining = SHENG_FPC_ENROLL_STEPS;
        if (ta_status) *ta_status = -16;
        return 0;
    }
    gState.has_pending = 0;
    if (remaining) *remaining = gState.last_rem;
    if (gState.last_vb == 0u) {
        if (ta_status) *ta_status = 0;
    } else if (gState.last_vb == 1094u) {
        /* Duplicate region: prompt user to move finger slightly */
        if (ta_status) *ta_status = -16;
    } else {
        if (ta_status) *ta_status = -2;
    }
    return 0;
}

int sheng_fpc_end_enroll(sheng_fpc_client *c, uint32_t *fid, int32_t *ta_status)
{
    if (!c || c->fd < 0) return -1;
    uint32_t grp = gState.last_grp ? gState.last_grp : JINGHU_FP_GROUP;
    uint32_t enrolled_fid = gState.last_fid;
    uint8_t sv[108] = {0};
    wr_le32(sv + 0x60, grp);
    wr_le32(sv + 0x64, enrolled_fid);
    uint32_t vb = 0;
    if (gf_invoke(1012u, sv, sizeof(sv), 1u, &vb) != 0 || vb != 0u) {
        if (ta_status) *ta_status = (int32_t)(vb ? vb : 1u);
        gState.mode = JINGHU_MODE_IDLE;
        return -2;
    }
    uint8_t post[104] = {0};
    (void)gf_invoke(1008u, post, sizeof(post), 1u, &vb);
    gState.mode = JINGHU_MODE_IDLE;
    if (fid) *fid = enrolled_fid;
    if (ta_status) *ta_status = 0;
    return fs_save_blob(c->db_path);
}

int sheng_fpc_begin_identify(sheng_fpc_client *c, uint32_t *enrolled_count, int32_t *ta_status)
{
    if (ta_status) *ta_status = -1;
    if (goodix_init(c, 0) != 0) return -1;

    sheng_fpc_fid fids[SHENG_FPC_MAX_IDENTITIES];
    uint32_t cnt = 0;
    int32_t l_st = -1;
    if (sheng_fpc_list(c, fids, SHENG_FPC_MAX_IDENTITIES, &cnt, &l_st) != 0) {
        if (ta_status) *ta_status = l_st;
        return -1;
    }
    if (enrolled_count) *enrolled_count = cnt;
    if (cnt == 0u) {
        if (ta_status) *ta_status = 0;
        return -2;
    }
    atomic_store(&gState.cancel_req, 0);
    if (rearm_authenticate(c) != 0) {
        if (ta_status) *ta_status = -1;
        return -1;
    }
    gState.mode = JINGHU_MODE_IDENTIFY;
    if (ta_status) *ta_status = 0;
    return 0;
}

int sheng_fpc_identify(sheng_fpc_client *c, uint32_t *matched_fid, uint32_t *matched,
                       int32_t *ta_status)
{
    if (!c || c->fd < 0) return -1;
    if (matched_fid) *matched_fid = 0;
    if (matched) *matched = 0;
    if (ta_status) *ta_status = 0;

    if (!gState.has_pending) {
        return 0;
    }
    gState.has_pending = 0;
    if (gState.last_vb == 0u && gState.last_fid != 0u) {
        if (matched_fid) *matched_fid = gState.last_fid;
        if (matched) *matched = 1u;
    } else {
        if (matched_fid) *matched_fid = 0u;
        if (matched) *matched = 0u;
    }
    return 0;
}

int sheng_fpc_identify_update(sheng_fpc_client *c, int *updated)
{
    if (updated) *updated = 0;
    if (!c || c->fd < 0) return -1;
    if (gState.last_upd && gState.last_fid != 0u && gState.last_vb == 0u) {
        uint8_t sv[108] = {0};
        uint32_t grp = gState.last_grp ? gState.last_grp : JINGHU_FP_GROUP;
        wr_le32(sv + 0x60, grp);
        wr_le32(sv + 0x64, gState.last_fid);
        uint32_t vb = 0;
        if (gf_invoke(1012u, sv, sizeof(sv), 1u, &vb) == 0 && vb == 0u) {
            if (fs_save_blob(c->db_path) == 0 && updated) {
                *updated = 1;
            }
        }
        gState.last_upd = 0;
    }
    return 0;
}

int sheng_fpc_list(sheng_fpc_client *c, sheng_fpc_fid *out, uint32_t max, uint32_t *count,
                   int32_t *ta_status)
{
    if (count) *count = 0;
    if (ta_status) *ta_status = -1;
    if (goodix_init(c, 0) != 0) return -1;

    uint8_t buf[180] = {0};
    uint32_t vb = 0;
    if (gf_invoke(1015u, buf, sizeof(buf), 1u, &vb) != 0 || vb != 0u) {
        if (ta_status) *ta_status = (int32_t)(vb ? vb : 1u);
        return -2;
    }
    uint32_t cnt = rd_le32(buf + 0x60);
    if (cnt > SHENG_FPC_MAX_IDENTITIES) cnt = SHENG_FPC_MAX_IDENTITIES;
    for (uint32_t i = 0; i < cnt && i < max; ++i) {
        out[i].fid = rd_le32(buf + 0x8C + i * 4u);
        out[i].ta_status = 0u;
    }
    if (count) *count = cnt;
    if (ta_status) *ta_status = 0;
    return 0;
}

int sheng_fpc_delete(sheng_fpc_client *c, uint32_t fid, int32_t *ta_status)
{
    if (ta_status) *ta_status = -1;
    if (goodix_init(c, 0) != 0) return -1;

    uint8_t buf[192] = {0};
    wr_le32(buf + 0x60, JINGHU_FP_GROUP);
    wr_le32(buf + 0x64, fid);
    uint32_t vb = 0;
    if (gf_invoke(1013u, buf, sizeof(buf), 1u, &vb) != 0 || vb != 0u) {
        if (ta_status) *ta_status = (int32_t)(vb ? vb : 1u);
        return -2;
    }
    if (ta_status) *ta_status = 0;
    return fs_save_blob(c ? c->db_path : JINGHU_FP_REEFS_PATH);
}

int sheng_fpc_save_db(sheng_fpc_client *c)
{
    return fs_save_blob(c ? c->db_path : JINGHU_FP_REEFS_PATH);
}

int sheng_fpc_arm_bio_unlock(sheng_fpc_client *c)
{
    (void)c;
    int val = 1;
    return sysctlbyname("kern.jinghu_fp_bio_unlock", NULL, NULL, &val, sizeof(val)) == 0 ? 0 : -1;
}

int sheng_fpc_add_acm_match(sheng_fpc_client *c, const sheng_fpc_acm_match *match)
{
    (void)c;
    if (!match || match->acm_context_len < 16u || match->acm_context_len > sizeof(match->acm_context)) {
        errno = EINVAL;
        return -1;
    }
    return sysctlbyname("kern.jinghu_fp_acm_match", NULL, NULL,
                        (void *)match->acm_context, match->acm_context_len) == 0 ? 0 : -1;
}
