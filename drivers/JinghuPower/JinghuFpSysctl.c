// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * JinghuFpSysctl.c — BSD sysctl telemetry & control bridge for JinghuFingerprint.cpp:
 *   - sysctl -n kern.jinghu_fp_status   : FF-A SP discovery, MiTEE SHM/memlog/ring & REE HW report
 *   - sysctl -n kern.jinghu_mitee_log   : Live MiTEE plaintext ring buffer tail
 *   - sudo sysctl -w kern.jinghu_fp_ctrl=N : 1=secboot session test, 2=sensor ON, 3=sensor OFF,
 *                                            4=RST pulse, 5=re-probe FF-A/MiTEE
 */

#include <sys/errno.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <stddef.h>
#include <stdint.h>

extern size_t jinghu_fp_format_status(char *out, size_t cap);
extern size_t jinghu_fp_format_memlog(char *out, size_t cap);
extern int jinghu_fp_control(int set, int value);
extern int jinghu_fp_bio_unlock_sync(void);
extern int jinghu_fp_acm_match_submit(const void *data, size_t len);
extern int jinghu_fp_ta_write_chunk(const void *data, size_t len);
extern size_t jinghu_fp_ta_get_info(void *out, size_t cap);
extern int jinghu_fp_invoke_submit(const void *data, size_t len);
extern size_t jinghu_fp_invoke_get_result(void *out, size_t cap);
extern uint32_t jinghu_fp_read_irq_raw(void);
extern int jinghu_fp_fs_import_blob(const void *data, size_t len);
extern size_t jinghu_fp_fs_export_blob(void *out, size_t cap);
extern uint8_t *jinghu_fp_get_scratch_buf(size_t *outCap);
extern uint8_t *jinghu_fp_alloc_fs_buf(size_t bytes);
extern void jinghu_fp_free_fs_buf(uint8_t *buf, size_t bytes);
extern size_t jinghu_fp_fs_export_size(void);
extern size_t jinghu_dock_format_status(char *out, size_t cap);
extern int jinghu_dock_control(int set, int value);
extern size_t jinghu_stylus_format_status(char *out, size_t cap);
extern int jinghu_touch_cmd_control(int set, int value);
extern int jinghu_mali_drain_control(int set, int value);
extern size_t jinghu_pogo_format_status(char *out, size_t cap);
extern int jinghu_pogo_control(int set, int value);
extern size_t jinghu_cam_format_status(char *out, size_t cap);
extern int jinghu_cam_control(int set, int value);
extern size_t jinghu_npu_format_status(char *out, size_t cap);
extern int jinghu_npu_control(int set, int value);
extern size_t jinghu_als_format_status(char *out, size_t cap);
extern int jinghu_als_inject_ctrl(int set, int value);
extern size_t jinghu_awdl_format_status(char *out, size_t cap);
extern size_t jinghu_sleep_format_status(char *out, size_t cap);
extern int jinghu_sleep_wake_after_ctrl(int set, int value);

SYSCTL_DECL(_kern);

static int jinghu_fp_status_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    char buf[1536];
    size_t n = jinghu_fp_format_status(buf, sizeof(buf));
    if (n == 0) {
        return ENOENT;
    }
    return SYSCTL_OUT(req, buf, n + 1);
}

static char g_mitee_log_buf[16384];
static uint8_t g_ta_chunk_buf[65536 + 16];

static int jinghu_mitee_log_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    size_t n = jinghu_fp_format_memlog(g_mitee_log_buf, sizeof(g_mitee_log_buf));
    if (n == 0) {
        return ENOENT;
    }
    return SYSCTL_OUT(req, g_mitee_log_buf, n + 1);
}

static int jinghu_fp_ctrl_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    int val = jinghu_fp_control(0, 0);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err != 0 || req->newptr == USER_ADDR_NULL) {
        return err;
    }
    (void)jinghu_fp_control(1, val);
    return 0;
}

static int jinghu_fp_ta_data_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    if (req->newptr != USER_ADDR_NULL) {
        size_t n = req->newlen;
        if (n < 8 || n > sizeof(g_ta_chunk_buf)) {
            return EINVAL;
        }
        int err = SYSCTL_IN(req, g_ta_chunk_buf, n);
        if (err != 0) return err;
        int rc = jinghu_fp_ta_write_chunk(g_ta_chunk_buf, n);
        return (rc == 0) ? 0 : EINVAL;
    }
    uint32_t info[4] = {0, 0, 0, 0};
    size_t got = jinghu_fp_ta_get_info(info, sizeof(info));
    return SYSCTL_OUT(req, info, got);
}

static int jinghu_fp_invoke_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    size_t cap = 0;
    uint8_t *buf = jinghu_fp_get_scratch_buf(&cap);
    if (!buf || cap < 64) return ENOMEM;
    if (req->newptr != USER_ADDR_NULL) {
        size_t n = req->newlen;
        if (n < 24 || n > cap) {
            return EINVAL;
        }
        int err = SYSCTL_IN(req, buf, n);
        if (err != 0) return err;
        int rc = jinghu_fp_invoke_submit(buf, n);
        return (rc == 0) ? 0 : EBUSY;
    }
    size_t got = jinghu_fp_invoke_get_result(buf, cap);
    if (got == 0) return ENOENT;
    return SYSCTL_OUT(req, buf, got);
}

static int jinghu_fp_irq_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    int val = (int)jinghu_fp_read_irq_raw();
    return sysctl_handle_int(oidp, &val, 0, req);
}

static int jinghu_fp_bio_unlock_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    int val = 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err != 0 || req->newptr == USER_ADDR_NULL) {
        return err;
    }
    int rc = jinghu_fp_bio_unlock_sync();
    if (rc == 0) return 0;
    return (rc == -45) ? ENOTSUP : EPERM;
}

static int jinghu_fp_acm_match_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    if (req->newptr == USER_ADDR_NULL) {
        return EINVAL;
    }
    size_t n = req->newlen;
    if (n < 16 || n > 256) {
        return EINVAL;
    }
    uint8_t buf[256];
    int err = SYSCTL_IN(req, buf, n);
    if (err != 0) return err;
    int rc = jinghu_fp_acm_match_submit(buf, n);
    if (rc == 0) return 0;
    return (rc == -45) ? ENOTSUP : ENOENT;
}

static int jinghu_fp_fs_blob_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    if (req->newptr != USER_ADDR_NULL) {
        size_t n = req->newlen;
        if (n < 16 || n > (16u * 1024u * 1024u)) {
            return EINVAL;
        }
        uint8_t *buf = jinghu_fp_alloc_fs_buf(n);
        if (!buf) return ENOMEM;
        int err = SYSCTL_IN(req, buf, n);
        int rc = (err == 0) ? jinghu_fp_fs_import_blob(buf, n) : err;
        jinghu_fp_free_fs_buf(buf, n);
        if (err != 0) return err;
        return (rc == 0) ? 0 : EINVAL;
    }
    size_t need = jinghu_fp_fs_export_size();
    if (need < 16 || need > (16u * 1024u * 1024u)) return ENOENT;
    /* Support sysctl size query (oldptr == NULL) cleanly! */
    if (req->oldptr == USER_ADDR_NULL) {
        return SYSCTL_OUT(req, NULL, need);
    }
    uint8_t *buf = jinghu_fp_alloc_fs_buf(need);
    if (!buf) return ENOMEM;
    size_t got = jinghu_fp_fs_export_blob(buf, need);
    int err = (got > 0) ? SYSCTL_OUT(req, buf, got) : ENOENT;
    jinghu_fp_free_fs_buf(buf, need);
    return err;
}

static int jinghu_dock_status_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    char buf[1024];
    size_t n = jinghu_dock_format_status(buf, sizeof(buf));
    if (n == 0) return ENOENT;
    return SYSCTL_OUT(req, buf, n + 1);
}

static int jinghu_dock_tx_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    int val = jinghu_dock_control(0, 0);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err != 0 || req->newptr == USER_ADDR_NULL) {
        return err;
    }
    int rc = jinghu_dock_control(1, val);
    return (rc == 0) ? 0 : ((rc == -13) ? EACCES : EINVAL);
}

static int jinghu_stylus_status_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    char buf[1024];
    size_t n = jinghu_stylus_format_status(buf, sizeof(buf));
    if (n == 0) return ENOENT;
    return SYSCTL_OUT(req, buf, n + 1);
}

static int jinghu_touch_cmd_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    int val = jinghu_touch_cmd_control(0, 0);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err != 0 || req->newptr == USER_ADDR_NULL) {
        return err;
    }
    int rc = jinghu_touch_cmd_control(1, val);
    return (rc == 0) ? 0 : EINVAL;
}

static int jinghu_mali_drain_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    int val = jinghu_mali_drain_control(0, 0);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err != 0 || req->newptr == USER_ADDR_NULL) {
        return err;
    }
    int rc = jinghu_mali_drain_control(1, val);
    return (rc == 0) ? 0 : EINVAL;
}

static int jinghu_pogo_status_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    char buf[1024];
    size_t n = jinghu_pogo_format_status(buf, sizeof(buf));
    if (n == 0) return ENOENT;
    return SYSCTL_OUT(req, buf, n + 1);
}

static int jinghu_pogo_ctrl_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    int val = jinghu_pogo_control(0, 0);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err != 0 || req->newptr == USER_ADDR_NULL) {
        return err;
    }
    int rc = jinghu_pogo_control(1, val);
    return (rc == 0) ? 0 : EINVAL;
}

static int jinghu_cam_status_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    char buf[1024];
    size_t n = jinghu_cam_format_status(buf, sizeof(buf));
    if (n == 0) return ENOENT;
    return SYSCTL_OUT(req, buf, n + 1);
}

static int jinghu_cam_ctrl_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    int val = jinghu_cam_control(0, 0);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err != 0 || req->newptr == USER_ADDR_NULL) {
        return err;
    }
    int rc = jinghu_cam_control(1, val);
    return (rc == 0) ? 0 : EINVAL;
}

static int jinghu_npu_status_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    char buf[1024];
    size_t n = jinghu_npu_format_status(buf, sizeof(buf));
    if (n == 0) return ENOENT;
    return SYSCTL_OUT(req, buf, n + 1);
}

static int jinghu_npu_ctrl_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    int val = jinghu_npu_control(0, 0);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err != 0 || req->newptr == USER_ADDR_NULL) {
        return err;
    }
    int rc = jinghu_npu_control(1, val);
    return (rc == 0) ? 0 : EINVAL;
}

static const char d_fp_status[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) MiTEE FF-A & side fingerprint status";
static const char d_mitee_log[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) live MiTEE plaintext memlog tail";
static const char d_fp_ctrl[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) MiTEE/FP control (1=secboot,2=pwr_on,3=pwr_off,4=rst,6=ls+rst,20=gf_open,21=gf_close,22=ffa_share_test)";
static const char d_fp_ta_data[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) MiTEE TA binary staging buffer";
static const char d_fp_invoke[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) MiTEE GF_TA async command invoke bridge";
static const char d_fp_irq[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) live GPIO_005 fingerprint IRQ pin level (0/1)";
static const char d_fp_bio_unlock[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) root-only synchronous AKS BioUnlocked arm";
static const char d_fp_acm_match[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) root-only MinimalAppleACM Touch ID credential attach";
static const char d_fp_fs_blob[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) MiTEE REE_FS serialized persistence blob";
static const char d_dock_status[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) SC9625 magnetic pen dock telemetry";
static const char d_dock_tx[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) SC9625 Hall-interlocked TX (0=off,1=8s_wake,2=charge,10=auto_off,11=auto_on)";
static const char d_stylus_status[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) Goodix 7997F Active Stylus & BLE HOGP tap telemetry";
static const char d_touch_cmd[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) Goodix 7997F live mode/cmd control (1=thp,2=b_array,3=modeA,4=re_a4_6d,5=dump,0x1000CCDD=raw)";
static const char d_mali_drain[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) Mali compositor drain cap in microseconds (0..20000)";
static const char d_pogo_status[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) Nanosic WN8030 Pogo magnetic keyboard/trackpad telemetry";
static const char d_pogo_ctrl[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) Pogo control (1=reinit/fw_load,2=power_off,3=handshake)";
static const char d_cam_status[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) Stage-2 WL28661D & Front/Rear camera sensor probe telemetry";
static const char d_cam_ctrl[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) Camera on-demand probe (1=rear_sensor0,2=front_sensor1,3=ro_refresh)";
static const char d_npu_status[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) XRING O1 VIP9000 NanoQI MP6 NPU/HPC telemetry";
static const char d_npu_ctrl[] __attribute__((section("__DATA_CONST,__const"))) =
    "Xiaomi Pad 7 Ultra (jinghu) NPU control (0=off,1=power+smmu_probe,2=vring_selftest,177/355/538/855/1200=OPP MHz)";

SYSCTL_PROC(_kern, OID_AUTO, jinghu_fp_status,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, jinghu_fp_status_handler, "A", d_fp_status);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_mitee_log,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, jinghu_mitee_log_handler, "A", d_mitee_log);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_fp_ctrl,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, jinghu_fp_ctrl_handler, "I", d_fp_ctrl);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_fp_ta_data,
            CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, jinghu_fp_ta_data_handler, "S", d_fp_ta_data);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_fp_invoke,
            CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, jinghu_fp_invoke_handler, "S", d_fp_invoke);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_fp_irq,
            CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, jinghu_fp_irq_handler, "I", d_fp_irq);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_fp_bio_unlock,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, jinghu_fp_bio_unlock_handler, "I", d_fp_bio_unlock);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_fp_acm_match,
            CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, jinghu_fp_acm_match_handler, "S", d_fp_acm_match);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_fp_fs_blob,
            CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, jinghu_fp_fs_blob_handler, "S", d_fp_fs_blob);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_dock_status,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, jinghu_dock_status_handler, "A", d_dock_status);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_dock_tx,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            NULL, 0, jinghu_dock_tx_handler, "I", d_dock_tx);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_stylus_status,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, jinghu_stylus_status_handler, "A", d_stylus_status);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_touch_cmd,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, jinghu_touch_cmd_handler, "I", d_touch_cmd);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_mali_drain_us,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, jinghu_mali_drain_handler, "I", d_mali_drain);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_pogo_status,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, jinghu_pogo_status_handler, "A", d_pogo_status);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_pogo_ctrl,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, jinghu_pogo_ctrl_handler, "I", d_pogo_ctrl);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_cam_status,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, jinghu_cam_status_handler, "A", d_cam_status);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_cam_ctrl,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, jinghu_cam_ctrl_handler, "I", d_cam_ctrl);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_npu_status,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, jinghu_npu_status_handler, "A", d_npu_status);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_npu_ctrl,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            NULL, 0, jinghu_npu_ctrl_handler, "I", d_npu_ctrl);

static int jinghu_als_status_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    char buf[512];
    size_t n = jinghu_als_format_status(buf, sizeof(buf));
    if (n == 0) return ENOENT;
    return SYSCTL_OUT(req, buf, n + 1);
}

static int jinghu_als_inject_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    int val = jinghu_als_inject_ctrl(0, 0);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err != 0 || req->newptr == USER_ADDR_NULL) return err;
    (void)jinghu_als_inject_ctrl(1, val);
    return 0;
}

static int jinghu_awdl_status_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    char buf[384];
    size_t n = jinghu_awdl_format_status(buf, sizeof(buf));
    if (n == 0) return ENOENT;
    return SYSCTL_OUT(req, buf, n + 1);
}

static int jinghu_sleep_status_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    char buf[384];
    size_t n = jinghu_sleep_format_status(buf, sizeof(buf));
    if (n == 0) return ENOENT;
    return SYSCTL_OUT(req, buf, n + 1);
}

static int jinghu_sleep_wake_after_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    int val = jinghu_sleep_wake_after_ctrl(0, 0);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err != 0 || req->newptr == USER_ADDR_NULL) return err;
    (void)jinghu_sleep_wake_after_ctrl(1, val);
    return 0;
}

static const char d_als_status[] __attribute__((section("__DATA_CONST,__const"))) =
    "Jinghu SensorHub stk3bcx ALS & CoreBrightness HID status";
static const char d_als_inject[] __attribute__((section("__DATA_CONST,__const"))) =
    "Jinghu ALS lux injection (-1=live sensor, >=0=lux)";
static const char d_awdl_status[] __attribute__((section("__DATA_CONST,__const"))) =
    "Jinghu MT6639 software AWDL (awdl0) status";
static const char d_sleep_status[] __attribute__((section("__DATA_CONST,__const"))) =
    "Jinghu XRING O1 PSCI platform sleep and wake status";
static const char d_sleep_wake[] __attribute__((section("__DATA_CONST,__const"))) =
    "Jinghu sleep test auto-wake seconds (0=off)";

SYSCTL_PROC(_kern, OID_AUTO, jinghu_als_status,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, jinghu_als_status_handler, "A", d_als_status);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_als_inject,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, jinghu_als_inject_handler, "I", d_als_inject);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_awdl_status,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, jinghu_awdl_status_handler, "A", d_awdl_status);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_sleep_status,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, jinghu_sleep_status_handler, "A", d_sleep_status);

extern size_t jinghu_ramoops_format_tail(char *out, size_t cap);

static int jinghu_ramoops_tail_handler SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    char buf[3072];
    size_t n = jinghu_ramoops_format_tail(buf, sizeof(buf));
    if (n == 0) return ENOENT;
    return SYSCTL_OUT(req, buf, n + 1);
}

static const char d_ramoops_tail[] __attribute__((section("__DATA_CONST,__const"))) =
    "Jinghu persistent violin_ramoops console ring tail";

SYSCTL_PROC(_kern, OID_AUTO, jinghu_sleep_wake_after,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, jinghu_sleep_wake_after_handler, "I", d_sleep_wake);

SYSCTL_PROC(_kern, OID_AUTO, jinghu_ramoops_tail,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, jinghu_ramoops_tail_handler, "A", d_ramoops_tail);

void jinghu_fp_sysctl_link_anchor(void) {}
