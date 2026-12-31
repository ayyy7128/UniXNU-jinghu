// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * jinghu-fp-cli.c — Native macOS 27.3 CLI for Xiaomi Pad 7 Ultra (jinghu / XRING O1)
 *                   Goodix 3956 (DUBAI_B) side fingerprint sensor via MiTEE FF-A kernel bridge.
 *
 * Build on tablet:
 *   clang -Wall -Wextra -O2 -arch arm64 jinghu-fp-cli.c -o jinghu-fp-cli
 *   codesign --force --sign - --pagesize 16384 --identifier org.unixnu.jinghu.fp.cli jinghu-fp-cli
 */

#include <CommonCrypto/CommonHMAC.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#define FP_DB_DIR         "/var/db/jinghu-fp"
#define FP_REEFS_PATH     "/var/db/jinghu-fp/reefs.bin"
#define FP_LOCK_PATH      "/var/db/jinghu-fp/.lock"
#define FP_INIT_STAMP     "/var/db/jinghu-fp/init_boot_uuid"
#define FP_DEFAULT_GROUP  1u

#define MODEL_TOTAL_SIZE  0x2490FCu
#define MODEL_CHUNK_SIZE  0x7CF9Cu
#define MODEL_LAST_SIZE   0x5528Cu
#define MODEL_PKT_SIZE    0x7D008u
#define IRQ_BUF_SIZE      53336u

static volatile sig_atomic_t g_stop = 0;

static void handle_stop_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void install_signal_handlers(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_stop_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
}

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

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static int open_op_lock(void)
{
    mkdir(FP_DB_DIR, 0700);
    int fd = open(FP_LOCK_PATH, O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX) != 0) {
        close(fd);
        return -1;
    }
    return fd;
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
    snprintf(buf, cap, "%s/%s", FP_DB_DIR, name);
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
    uint32_t info[4] = {};
    if (get_ta_info(info) != 0 || info[3] == 0) return 0;
    char cur[128] = {}, saved[128] = {};
    if (get_boot_uuid(cur, sizeof(cur)) != 0) return 0;
    FILE *f = fopen(FP_INIT_STAMP, "r");
    if (!f) return 0;
    size_t n = fread(saved, 1, sizeof(saved) - 1, f);
    fclose(f);
    saved[n] = '\0';
    while (n > 0 && (saved[n - 1] == '\n' || saved[n - 1] == '\r')) saved[--n] = '\0';
    return strcmp(cur, saved) == 0;
}

static void mark_boot_initialized(void)
{
    char cur[128] = {};
    if (get_boot_uuid(cur, sizeof(cur)) != 0) return;
    int fd = open(FP_INIT_STAMP, O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0) {
        (void)write(fd, cur, strlen(cur));
        close(fd);
    }
}

static int fs_load_blob(void)
{
    size_t len = 0;
    uint8_t *blob = read_file_all(FP_REEFS_PATH, &len);
    if (!blob) return 0; /* Fresh start */
    int rc = sysctlbyname("kern.jinghu_fp_fs_blob", NULL, NULL, blob, len);
    free(blob);
    return rc;
}

static int fs_save_blob(void)
{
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
    mkdir(FP_DB_DIR, 0700);
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", FP_REEFS_PATH, (int)getpid());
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
    if (rename(tmp, FP_REEFS_PATH) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static int upload_ta(void)
{
    char path[256];
    if (!resolve_asset("gf_ta.ta", path, sizeof(path))) {
        fprintf(stderr, "Missing gf_ta.ta\n");
        return -1;
    }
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
        .param_types = 2u, /* Static TMEM up to 512 KiB */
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
    uint64_t deadline = now_ms() + 15000ULL;
    while (now_ms() < deadline) {
        usleep(1500);
        size_t got = rsp_cap;
        if (sysctlbyname("kern.jinghu_fp_invoke", rsp, &got, NULL, 0) != 0 || got < sizeof(struct FpInvokeRspHdr)) {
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
    if (!resolve_asset(asset_name, path, sizeof(path))) {
        fprintf(stderr, "Missing %s\n", asset_name);
        return -1;
    }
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
            fprintf(stderr, "Model %s chunk %u failed (vb=%u)\n", asset_name, i, vb);
            ok = -1;
            break;
        }
    }
    free(pkt);
    free(mdata);
    return ok;
}

static int do_init(int force)
{
    if (!force && is_boot_initialized()) return 0;

    (void)fs_load_blob();
    uint32_t info[4] = {};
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
    if (get_ta_info(info) != 0 || info[3] == 0u) {
        fprintf(stderr, "Failed to open GF_TA session\n");
        return -1;
    }

    uint32_t vb = 0;
    uint8_t det[528] = {};
    det[0x208] = 4;
    if (gf_invoke(1000u, det, sizeof(det), 1u, &vb) != 0 || vb != 0u) {
        sysctl_set_int("kern.jinghu_fp_ctrl", 4);
        usleep(50000);
        memset(det, 0, sizeof(det));
        det[0x208] = 4;
        if (gf_invoke(1000u, det, sizeof(det), 1u, &vb) != 0 || vb != 0u) {
            fprintf(stderr, "GF_CMD_DETECT_SENSOR failed (vb=%u)\n", vb);
            return -1;
        }
    }

    uint8_t init_buf[344] = {};
    if (gf_invoke(1001u, init_buf, sizeof(init_buf), 1u, &vb) != 0 || vb != 0u) {
        fprintf(stderr, "GF_CMD_INIT failed (vb=%u)\n", vb);
        return -1;
    }
    if (upload_model("gf_model_asp.bin") != 0 || upload_model("gf_model_mistouch.bin") != 0) {
        return -1;
    }
    uint8_t fin_buf[104] = {};
    if (gf_invoke(1005u, fin_buf, sizeof(fin_buf), 1u, &vb) != 0 || vb != 0u) {
        fprintf(stderr, "GF_CMD_INIT_FINISHED failed (vb=%u)\n", vb);
        return -1;
    }
    uint8_t grp_buf[612] = {};
    wr_le32(grp_buf + 0x60, FP_DEFAULT_GROUP);
    const char *gp = "/data/vendor_de/0/fpdata";
    memcpy(grp_buf + 0x64, gp, strlen(gp));
    if (gf_invoke(1014u, grp_buf, sizeof(grp_buf), 1u, &vb) != 0 || vb != 0u) {
        fprintf(stderr, "GF_CMD_SET_ACTIVE_GROUP failed (vb=%u)\n", vb);
        return -1;
    }
    uint8_t scr_buf[104] = {};
    (void)gf_invoke(1017u, scr_buf, sizeof(scr_buf), 1u, &vb);
    (void)fs_save_blob();
    mark_boot_initialized();
    return 0;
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

static int do_enumerate(uint32_t *fids_out, uint32_t max_fids, uint32_t *count_out)
{
    uint8_t buf[180] = {};
    uint32_t vb = 0;
    if (gf_invoke(1015u, buf, sizeof(buf), 1u, &vb) != 0 || vb != 0u) return -1;
    /* Verified live on Goodix 3956: +0x60=count, +0x64..0x8B=group_ids[10], +0x8C..0xB3=finger_ids[10] */
    uint32_t cnt = rd_le32(buf + 0x60);
    if (cnt > 10u) cnt = 10u;
    if (count_out) *count_out = cnt;
    for (uint32_t i = 0; i < cnt && i < max_fids; ++i) {
        fids_out[i] = rd_le32(buf + 0x8C + i * 4u);
    }
    return 0;
}

static void play_sound_async(const char *path)
{
    if (!path || access(path, R_OK) != 0) return;
    char *args[] = { (char *)"/usr/bin/afplay", (char *)"-v", (char *)"0.4", (char *)path, NULL };
    char *env[]  = { (char *)"PATH=/usr/bin:/bin", NULL };
    posix_spawn_file_actions_t act;
    posix_spawn_file_actions_init(&act);
    posix_spawn_file_actions_addopen(&act, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&act, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&act, 2, "/dev/null", O_WRONLY, 0);
    pid_t pid = -1;
    (void)posix_spawn(&pid, "/usr/bin/afplay", &act, NULL, args, env);
    posix_spawn_file_actions_destroy(&act);
}

static int do_enroll(uint32_t idle_sec)
{
    if (do_init(0) != 0) return 1;
    uint8_t cancel_buf[104] = {};
    uint32_t vb = 0;
    (void)gf_invoke(1009u, cancel_buf, sizeof(cancel_buf), 1u, &vb);

    uint8_t pre_buf[104] = {};
    if (gf_invoke(1006u, pre_buf, sizeof(pre_buf), 1u, &vb) != 0 || vb != 0u) {
        fprintf(stderr, "PRE_ENROLL failed (vb=%u)\n", vb);
        return 1;
    }
    uint64_t chal = rd_le64(pre_buf + 0x60);

    uint8_t enr_buf[176] = {};
    wr_le32(enr_buf + 0x60, FP_DEFAULT_GROUP);
    uint8_t tok[69] = {};
    tok[0] = 0;
    wr_le64(tok + 1, chal);
    wr_le64(tok + 9, FP_DEFAULT_GROUP);
    uint8_t zero_key[32] = {};
    CCHmac(kCCHmacAlgSHA256, zero_key, sizeof(zero_key), tok, 37, tok + 37);
    memcpy(enr_buf + 0x6A, tok, sizeof(tok));

    if (gf_invoke(1007u, enr_buf, sizeof(enr_buf), 1u, &vb) != 0 || vb != 0u) {
        fprintf(stderr, "GF_CMD_ENROLL failed (vb=%u)\n", vb);
        return 1;
    }

    printf("Enrollment started (idle timeout %us, resets on every touch). Touch & lift...\n", idle_sec);
    fflush(stdout);
    play_sound_async("/System/Library/Sounds/Pop.aiff");

    uint8_t *irq_buf = (uint8_t *)malloc(IRQ_BUF_SIZE);
    if (!irq_buf) return 1;

    uint64_t idle_deadline = now_ms() + (uint64_t)idle_sec * 1000ULL;
    uint64_t hard_deadline = now_ms() + 240000ULL; /* 4 min hard cap */
    int rc = 1;
    while (!g_stop && now_ms() < idle_deadline && now_ms() < hard_deadline) {
        int irq = 0;
        if (sysctl_get_int("kern.jinghu_fp_irq", &irq) == 0 && irq == 1) {
            idle_deadline = now_ms() + (uint64_t)idle_sec * 1000ULL;
            if (run_irq_chain(irq_buf, &vb) == 0) {
                uint32_t irq_type = rd_le32(irq_buf + 0x60);
                uint32_t grp = rd_le32(irq_buf + 0x74);
                uint32_t fid = rd_le32(irq_buf + 0x78);
                uint16_t rem = rd_le16(irq_buf + 0x7C);
                if (irq_type & 0x02u) {
                    printf("activity=down\n");
                    fflush(stdout);
                }
                if (irq_type & 0x04u) {
                    printf("activity=lift\n");
                    fflush(stdout);
                }
                if (irq_type & 0x80u) {
                    if (vb == 0u) {
                        printf("Captured! fid=%u remaining=%u total=26\n", fid, rem);
                        fflush(stdout);
                        if (rem == 0u) {
                            uint8_t sv[108] = {};
                            wr_le32(sv + 0x60, grp ? grp : FP_DEFAULT_GROUP);
                            wr_le32(sv + 0x64, fid);
                            if (gf_invoke(1012u, sv, sizeof(sv), 1u, &vb) != 0 || vb != 0u) {
                                fprintf(stderr, "GF_CMD_SAVE failed (vb=%u / 0x%x)\n", vb, vb);
                                play_sound_async("/System/Library/Sounds/Basso.aiff");
                                rc = 1;
                            } else {
                                uint8_t post[104] = {};
                                (void)gf_invoke(1008u, post, sizeof(post), 1u, &vb);
                                if (fs_save_blob() == 0) {
                                    printf("Enrolled and saved fid=%u successfully!\n", fid);
                                    fflush(stdout);
                                    play_sound_async("/System/Library/Sounds/Glass.aiff");
                                    rc = 0;
                                } else {
                                    fprintf(stderr, "Saved in TEE but reefs.bin write failed\n");
                                    rc = 1;
                                }
                            }
                            break;
                        } else {
                            play_sound_async("/System/Library/Sounds/Tink.aiff");
                        }
                    } else if (vb == 1094u) {
                        printf("duplicate remaining=%u\n", rem);
                        fflush(stdout);
                        play_sound_async("/System/Library/Sounds/Funk.aiff");
                    } else {
                        printf("retry err=%u remaining=%u\n", vb, rem);
                        fflush(stdout);
                    }
                }
            }
            usleep(20000);
        } else {
            usleep(8000);
        }
    }
    if (rc != 0) {
        if (g_stop) fprintf(stderr, "Enrollment cancelled\n");
        else fprintf(stderr, "Enrollment timeout\n");
        (void)gf_invoke(1009u, cancel_buf, sizeof(cancel_buf), 1u, &vb);
    }
    free(irq_buf);
    return rc;
}

static int rearm_authenticate(void)
{
    uint8_t cancel_buf[104] = {};
    uint32_t vb = 0;
    (void)gf_invoke(1009u, cancel_buf, sizeof(cancel_buf), 1u, &vb);
    usleep(12000);

    uint8_t auth_buf[120] = {};
    wr_le32(auth_buf + 0x60, FP_DEFAULT_GROUP);
    wr_le64(auth_buf + 0x68, 0ULL);
    wr_le32(auth_buf + 0x70, 0xFFFFFFFFu);
    if (gf_invoke(1010u, auth_buf, sizeof(auth_buf), 1u, &vb) == 0 && vb == 0u) {
        return 0;
    }

    /* Self-heal: hardware reset pulse + re-init + re-arm authenticate */
    sysctl_set_int("kern.jinghu_fp_ctrl", 4);
    usleep(40000);
    if (do_init(1) != 0) return -1;
    memset(auth_buf, 0, sizeof(auth_buf));
    wr_le32(auth_buf + 0x60, FP_DEFAULT_GROUP);
    wr_le64(auth_buf + 0x68, 0ULL);
    wr_le32(auth_buf + 0x70, 0xFFFFFFFFu);
    return (gf_invoke(1010u, auth_buf, sizeof(auth_buf), 1u, &vb) == 0 && vb == 0u) ? 0 : -1;
}

static void drain_finger_lift(uint8_t *irq_buf)
{
    /* Wait briefly for finger-up / IRQ de-assertion so one failed press never
     * triggers back-to-back false failures or leaves Goodix 3956 stuck waiting
     * for finger-up before the next capture. */
    uint64_t end = now_ms() + 450ULL;
    while (!g_stop && now_ms() < end) {
        int irq = 0;
        if (sysctl_get_int("kern.jinghu_fp_irq", &irq) == 0 && irq == 1) {
            uint32_t vb = 0;
            if (run_irq_chain(irq_buf, &vb) == 0) {
                uint32_t irq_type = rd_le32(irq_buf + 0x60);
                if (irq_type & 0x04u) {
                    /* Clean finger-up observed */
                    usleep(10000);
                    return;
                }
            }
            usleep(12000);
        } else {
            /* IRQ line quiet; wait a short debounce then allow immediate retry */
            usleep(25000);
            if (sysctl_get_int("kern.jinghu_fp_irq", &irq) == 0 && irq == 0) {
                return;
            }
        }
    }
}

static int do_identify(uint32_t timeout_ms)
{
    if (do_init(0) != 0) return 2;
    uint32_t fids[16] = {};
    uint32_t cnt = 0;
    if (do_enumerate(fids, 16u, &cnt) == 0 && cnt == 0u) {
        return 2; /* No enrolled fingers */
    }

    uint8_t cancel_buf[104] = {};
    uint32_t vb = 0;
    if (rearm_authenticate() != 0) {
        return 1;
    }

    uint8_t *irq_buf = (uint8_t *)malloc(IRQ_BUF_SIZE);
    if (!irq_buf) return 1;

    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    int attempts = 0;
    int matched = 0;
    int saw_down = 0;
    while (!g_stop && now_ms() < deadline && attempts < 5) {
        int irq = 0;
        if (sysctl_get_int("kern.jinghu_fp_irq", &irq) == 0 && irq == 1) {
            if (run_irq_chain(irq_buf, &vb) == 0) {
                uint32_t irq_type = rd_le32(irq_buf + 0x60);
                uint32_t grp = rd_le32(irq_buf + 0x74);
                uint32_t fid = rd_le32(irq_buf + 0x78);
                uint8_t upd = irq_buf[0x84];
                if ((irq_type & 0x02u) && !saw_down) {
                    saw_down = 1;
                    printf("FINGER_DOWN\n");
                    fflush(stdout);
                }
                if (irq_type & 0x04u) {
                    saw_down = 0;
                }
                if (irq_type & 0x80u) {
                    saw_down = 0;
                    if (vb == 0u && fid != 0u) {
                        matched = 1;
                        printf("MATCH fid=%u grp=%u\n", fid, grp);
                        fflush(stdout);
                        if (upd) {
                            uint8_t sv[108] = {};
                            wr_le32(sv + 0x60, grp ? grp : FP_DEFAULT_GROUP);
                            wr_le32(sv + 0x64, fid);
                            if (gf_invoke(1012u, sv, sizeof(sv), 1u, &vb) == 0 && vb == 0u) {
                                (void)fs_save_blob();
                            }
                        }
                        break;
                    }
                    attempts++;
                    printf("NO_MATCH attempt=%d vb=%u\n", attempts, vb);
                    fflush(stdout);
                    if (attempts < 5 && !g_stop) {
                        /* Drain finger lift and cleanly re-arm Goodix 3956 TA so
                         * the next touch is just as sensitive as the first try. */
                        drain_finger_lift(irq_buf);
                        if (rearm_authenticate() != 0) break;
                        uint64_t ext = now_ms() + 15000ULL;
                        if (ext > deadline) deadline = ext;
                    }
                }
            }
            usleep(6000);
        } else {
            usleep(4000);
        }
    }
    (void)gf_invoke(1009u, cancel_buf, sizeof(cancel_buf), 1u, &vb);
    free(irq_buf);
    return matched ? 0 : 1;
}

static int do_remove(uint32_t fid)
{
    if (do_init(0) != 0) return 1;
    uint8_t buf[192] = {};
    wr_le32(buf + 0x60, FP_DEFAULT_GROUP);
    wr_le32(buf + 0x64, fid);
    uint32_t vb = 0;
    if (gf_invoke(1013u, buf, sizeof(buf), 1u, &vb) != 0 || vb != 0u) {
        fprintf(stderr, "GF_CMD_REMOVE(%u) failed (vb=%u)\n", fid, vb);
        return 1;
    }
    (void)fs_save_blob();
    printf("Removed fid=%u\n", fid);
    fflush(stdout);
    return 0;
}

int main(int argc, char **argv)
{
    install_signal_handlers();
    if (argc < 2) {
        fprintf(stderr, "Usage: %s init|list|enroll [sec]|identify [ms]|remove|delete <fid>|save\n", argv[0]);
        return 2;
    }
    int lockfd = open_op_lock();
    if (lockfd < 0) {
        fprintf(stderr, "Failed to acquire %s\n", FP_LOCK_PATH);
        return 1;
    }

    int rc = 0;
    const char *cmd = argv[1];
    if (strcmp(cmd, "init") == 0) {
        rc = (do_init(argc > 2 && strcmp(argv[2], "--force") == 0) == 0) ? 0 : 1;
        if (rc == 0) printf("OK\n");
    } else if (strcmp(cmd, "list") == 0) {
        if (do_init(0) != 0) {
            rc = 1;
        } else {
            uint32_t fids[16] = {};
            uint32_t cnt = 0;
            if (do_enumerate(fids, 16u, &cnt) != 0) {
                rc = 1;
            } else {
                printf("count=%u", cnt);
                for (uint32_t i = 0; i < cnt; ++i) printf(" %u", fids[i]);
                printf("\n");
                for (uint32_t i = 0; i < cnt; ++i) printf("fid=%u\n", fids[i]);
            }
        }
    } else if (strcmp(cmd, "enroll") == 0) {
        uint32_t sec = (argc > 2) ? (uint32_t)strtoul(argv[2], NULL, 10) : 40u;
        if (sec < 5u || sec > 120u) sec = 40u;
        rc = do_enroll(sec);
    } else if (strcmp(cmd, "identify") == 0) {
        uint32_t ms = (argc > 2) ? (uint32_t)strtoul(argv[2], NULL, 10) : 10000u;
        if (ms < 1000u || ms > 120000u) ms = 60000u;
        rc = do_identify(ms);
    } else if ((strcmp(cmd, "remove") == 0 || strcmp(cmd, "delete") == 0) && argc > 2) {
        rc = do_remove((uint32_t)strtoul(argv[2], NULL, 10));
    } else if (strcmp(cmd, "save") == 0) {
        rc = (fs_save_blob() == 0) ? 0 : 1;
    } else {
        fprintf(stderr, "Unknown command: %s\n", cmd);
        rc = 2;
    }

    close(lockfd);
    return rc;
}
