// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef JINGHU_POGO_MT2_H
#define JINGHU_POGO_MT2_H

#include <stdint.h>
#include <stdbool.h>


#ifndef MT2_RODATA
#define MT2_RODATA
#endif

// Magic Trackpad 2 HID descriptor and MTInit replies, checked against VoodooInput.
struct GetTabEntry { uint8_t rid, off, len; };
struct SetTabEntry { uint8_t cmd, plen; };
struct PropU64Entry { uint16_t key_off; uint32_t val; };

struct Mt2Rodata {
    uint8_t report_desc[110];     /* 0 */
    uint8_t report_db[74];        /* 110 */
    uint8_t rep_00[2];            /* 184 */
    uint8_t rep_02[2];            /* 186 */
    uint8_t rep_c8[2];            /* 188 */
    struct GetTabEntry get_tab[10];
    struct SetTabEntry set_tab[8];
    struct PropU64Entry prop_tab[6];
    char    s_AppleInc[11];
    char    s_Manufacturer[13];
    char    s_VersionNumber[14];
    char    s_LocationID[11];
    char    s_PrimaryUsagePage[17];
    char    s_PrimaryUsage[13];
    char    s_VendorID[9];
    char    s_ProductID[10];
    char    s_BuiltIn[9];
};

#define RO_OFF(field) ((uint16_t)__builtin_offsetof(struct Mt2Rodata, field))

static const struct Mt2Rodata mt2_rodata MT2_RODATA = {
    .report_desc = {
        0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x03,
        0x15, 0x00, 0x25, 0x01, 0x85, 0x02, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05,
        0x81, 0x01, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x02,
        0x81, 0x06, 0x95, 0x04, 0x75, 0x08, 0x81, 0x01, 0xc0, 0xc0, 0x05, 0x0d, 0x09, 0x05, 0xa1, 0x01,
        0x06, 0x00, 0xff, 0x09, 0x0c, 0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08, 0x95, 0x10, 0x85, 0x3f,
        0x81, 0x22, 0xc0, 0x06, 0x00, 0xff, 0x09, 0x0c, 0xa1, 0x01, 0x06, 0x00, 0xff, 0x09, 0x0c, 0x15,
        0x00, 0x26, 0xff, 0x00, 0x85, 0x44, 0x75, 0x08, 0x96, 0x6b, 0x05, 0x81, 0x00, 0xc0
    },
    .report_db = {
        /* 0..3 */   0xDB, 0x01, 0x02, 0x00,
        /* 4..5 */   0xD1, 0x81,
        /* 6..7 */   0x0D, 0x00,
        /* 8..20 */  0xD3, 0x01, 0x16, 0x1E, 0x03, 0x95, 0x00, 0x14, 0x1E, 0x62, 0x05, 0x00, 0x00,
        /* 21..22 */ 0x10, 0x00,
        /* 23..38 */ 0xD0, 0x02, 0x01, 0x00, 0x14, 0x01, 0x00, 0x1E, 0x00, 0x02, 0x14, 0x02, 0x01, 0x0E, 0x02, 0x00,
        /* 39..40 */ 0x07, 0x00,
        /* 41..47 */ 0xA1, 0x00, 0x00, 0x05, 0x00, 0xFC, 0x01,
        /* 48..49 */ 0x11, 0x00,
        /* 50..66 */ 0xD9, 0xF8, 0x2A, 0x00, 0x00, 0x70, 0x17, 0x00, 0x00, 0x44, 0xE3, 0x52, 0xFF, 0xBD, 0x1E, 0xE4, 0x26,
        /* 67..68 */ 0x05, 0x00,
        /* 69..73 */ 0x7F, 0x00, 0x00, 0x00, 0x00
    },
    .rep_00 = {0x00, 0x01},
    .rep_02 = {0x02, 0x01},
    .rep_c8 = {0xC8, 0x08},
    .get_tab = {
        {0x00, 184, 2},  {0x02, 186, 2},  {0xC8, 188, 2},
        {0xD1, 114, 2},  {0xD3, 118, 13}, {0xD0, 133, 16},
        {0xA1, 151, 7},  {0xD9, 160, 17}, {0x7F, 179, 5},
        {0xDB, 110, 74},
    },
    .set_tab = {
        {0xDB, 0x49}, {0xD1, 0x01}, {0xD3, 0x0C}, {0xD0, 0x0F},
        {0xA1, 0x06}, {0xD9, 0x10}, {0x7F, 0x04}, {0xC8, 0x01},
    },
    .prop_tab = {
        {RO_OFF(s_PrimaryUsagePage), 1u},
        {RO_OFF(s_PrimaryUsage),     2u},
        {RO_OFF(s_VendorID),         0x05ACu},
        {RO_OFF(s_ProductID),        832u},
        {RO_OFF(s_VersionNumber),    0x0804u},
        {RO_OFF(s_LocationID),       0x14400000u},
    },
    .s_AppleInc         = "Apple Inc.",
    .s_Manufacturer     = "Manufacturer",
    .s_VersionNumber    = "VersionNumber",
    .s_LocationID       = "LocationID",
    .s_PrimaryUsagePage = "PrimaryUsagePage",
    .s_PrimaryUsage     = "PrimaryUsage",
    .s_VendorID         = "VendorID",
    .s_ProductID        = "ProductID",
    .s_BuiltIn          = "Built-In",
};

static const char mt2_product[] MT2_RODATA = "Magic Trackpad 2";

struct Mt2FeatureReply {
    const uint8_t *bytes;
    uint8_t size;
};

static inline struct Mt2FeatureReply mt2_feature_reply(uint8_t id, uint8_t request, uint8_t ack[5])
{
    const struct Mt2Rodata *ro = &mt2_rodata;
    if (id == 1u) {
        for (unsigned i = 0; i < sizeof(ro->set_tab) / sizeof(ro->set_tab[0]); ++i) {
            if (ro->set_tab[i].cmd == request) {
                // MTInit asks for the surface description directly after selecting D9.
                if (request == 0xD9u) {
                    struct Mt2FeatureReply reply = {ro->report_db + 50, 17};
                    return reply;
                }
                ack[0] = 1u;
                ack[1] = request;
                ack[2] = 0u;
                ack[3] = ro->set_tab[i].plen;
                ack[4] = 0u;
                struct Mt2FeatureReply reply = {ack, 5};
                return reply;
            }
        }
    } else {
        for (unsigned i = 0; i < sizeof(ro->get_tab) / sizeof(ro->get_tab[0]); ++i) {
            if (ro->get_tab[i].rid == id) {
                struct Mt2FeatureReply reply = {(const uint8_t *)ro + ro->get_tab[i].off,
                                               ro->get_tab[i].len};
                return reply;
            }
        }
    }
    struct Mt2FeatureReply absent = {0, 0};
    return absent;
}

struct Mt2Finger {
    uint32_t position;
    uint32_t pressure_and_size;
    uint8_t identity;
} __attribute__((packed));

struct Mt2Input {
    uint8_t report_id;
    uint8_t button;
    uint8_t reserved[5];
    uint8_t active;
    uint8_t subtype;
    uint8_t timestamp[3];
    struct Mt2Finger fingers[6]; // Up to three current and three just-lifted contacts.
} __attribute__((packed));

#if defined(__cplusplus)
static_assert(sizeof(Mt2Finger) == 9 && sizeof(Mt2Input) == 66, "MT2 wire layout");
#else
_Static_assert(sizeof(struct Mt2Finger) == 9 && sizeof(struct Mt2Input) == 66, "MT2 wire layout");
#endif

struct Mt2TouchState {
    uint64_t start_ns;
    uint32_t last_ms;
    uint16_t prev_mask;
    uint8_t prev_button;
    uint8_t has_ts;
    uint32_t last_position[15];
};

static inline uint16_t mt2_read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline void mt2_timestamp(struct Mt2Input *report, uint32_t ms)
{
    // Bit 0 is deviceButtonState; keep bit 2 (hostClickEnabled) clear so macOS
    // consumes the keyboard's physical click state directly instead of Force Touch.
    report->timestamp[0] = (uint8_t)((ms << 3) | (report->button & 1u));
    report->timestamp[1] = (uint8_t)(ms >> 5);
    report->timestamp[2] = (uint8_t)(ms >> 13);
}

typedef void (*Mt2Send)(void *device, const void *bytes, uint32_t length);

static inline __attribute__((always_inline)) void mt2_publish_tp27(
    struct Mt2TouchState *state, void *device, const uint8_t *packet, uint64_t ns, Mt2Send send)
{
    struct Mt2Input report;
    report.report_id = 2u;
    report.button = packet ? packet[1] & 1u : 0u;
    for (unsigned i = 0; i < sizeof(report.reserved); ++i) report.reserved[i] = 0u;
    report.subtype = 0x31u;

    uint16_t current = 0;
    unsigned count = 0;

    for (unsigned i = 0; packet && i < 3u; ++i) {
        const uint8_t *contact = packet + 2u + i * 8u;
        if (!(contact[0] & 1u)) continue;
        // WN8030 can drop confidence on moving fingers. Keep each asserted tip.
        unsigned id = contact[1] % 15u;
        while (current & (1u << id)) {
            if (++id == 15u) id = 0;
        }

        // Scale to the centered 8134 x 5206 MT2 coordinate space, where Y increases upward.
        uint32_t x = mt2_read_le16(contact + 4);
        uint32_t y = mt2_read_le16(contact + 6);
        if (x > 3683u) x = 3683u;
        if (y > 2175u) y = 2175u;
        int32_t mx = (int32_t)((x * 144738u) >> 16) - 4067;
        int32_t my = 2603 - (int32_t)((y * 156865u) >> 16);
        uint32_t pressure = report.button ? 120u : mt2_read_le16(contact + 2) >> 3;
        if (pressure < 10u) pressure = 10u;
        if (!report.button && pressure > 50u) pressure = 50u;
        if (pressure > 120u) pressure = 120u;

        bool continued = (state->prev_mask & (1u << id)) != 0u;
        uint32_t finger = continued ? (state->last_position[id] >> 26) & 7u : 2u + i;
        uint32_t position = ((uint32_t)mx & 0x1FFFu) | (((uint32_t)my & 0x1FFFu) << 13)
                            | (finger << 26);
        struct Mt2Finger *f = &report.fingers[count++];
        // The packed word carries two signed 13-bit coordinates, finger type and touch state.
        f->position = position | ((continued ? 4u : 3u) << 29);
        f->pressure_and_size = 0x000A1414u | (pressure << 24);
        f->identity = (uint8_t)((id + 1u) | 0x80u);
        state->last_position[id] = position;
        current |= (uint16_t)(1u << id);
    }

    uint32_t lifted = (uint32_t)(state->prev_mask & (uint16_t)~current);
    for (unsigned id = 0; lifted; ++id, lifted >>= 1) {
        if (!(lifted & 1u)) continue;
        struct Mt2Finger *f = &report.fingers[count++];
        f->position = state->last_position[id] | (7u << 29);
        f->pressure_and_size = 0;
        f->identity = (uint8_t)((id + 1u) | 0x80u);
    }

    if (!count && !report.button && !state->prev_button) return;
    if (!state->has_ts) {
        state->start_ns = ns;
        state->has_ts = 1u;
        state->last_ms = 0u;
    }
    uint32_t ms = (uint32_t)((ns >= state->start_ns ? (ns - state->start_ns) : 0u) / 1000000u);
    if (state->has_ts == 2u && (int32_t)(ms - state->last_ms) <= 0) ms = state->last_ms + 1u;
    state->has_ts = 2u;
    bool active = current || report.button;
    report.active = active ? 3u : 2u;
    mt2_timestamp(&report, ms);
    uint32_t length = 12u + count * sizeof(struct Mt2Finger);
    send(device, &report, length);

    if (!active) {
        // Finish the MT2 stop, inactive and empty sequence on the last lift.
        mt2_timestamp(&report, ++ms);
        send(device, &report, length);
        for (unsigned i = 0; i < count; ++i) report.fingers[i].position &= 0x03FFFFFFu;
        mt2_timestamp(&report, ++ms);
        send(device, &report, length);
        mt2_timestamp(&report, ++ms);
        send(device, &report, 12u);
    }
    state->last_ms = ms;
    state->prev_mask = current;
    state->prev_button = report.button;
}
#endif
