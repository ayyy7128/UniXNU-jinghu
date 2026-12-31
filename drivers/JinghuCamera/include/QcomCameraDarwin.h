// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * QcomCameraDarwin.h — Camera backend interface consumed by ShengVirtualUvc.cpp
 * on Xiaomi Pad 7 Ultra (jinghu / XRING O1), bridged to XringCameraProbe.cpp.
 */
#ifndef QCOM_CAMERA_DARWIN_H
#define QCOM_CAMERA_DARWIN_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct QcomCameraInfo {
    uint32_t rear_probed;
    uint32_t front_probed;
};

void qcom_camera_get_info(struct QcomCameraInfo *out);
int  qcom_camera_start(uint32_t camIdx);
int  qcom_camera_stop(uint32_t camIdx);
int  qcom_camera_grab_yuy2(uint32_t camIdx,
                           uint8_t *dstYuy2,
                           uint32_t dstW,
                           uint32_t dstH,
                           uint32_t *inOutSeq,
                           uint32_t waitMs);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_DARWIN_H */
