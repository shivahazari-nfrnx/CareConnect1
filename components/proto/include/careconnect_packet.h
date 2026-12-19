#pragma once

#include <cstddef>
#include <cstdint>

/**
 * @brief CareConnect LoRa Packet — exactly 14 bytes, packed.
 *
 * Shared across patient nodes, floor relays, and the gateway.
 *
 * Field layout (little-endian):
 *   [0]     version        Always 1
 *   [1]     type           See CC_TYPE_* below
 *   [2:3]   source_id      Originating device ID
 *   [4:5]   dest_id        Destination device ID (0x0100 = Gateway)
 *   [6:7]   msg_no         Monotonically increasing sequence number
 *   [8]     hops_flags     bits 0-3: hop count, bit 4: hub reachable only after check-ins,
 *                          bit 5: listening now, bit 6: reply wanted (HEARTBEAT),
 *                          bit 7: sent on a backup channel (ALERT / FWD)
 *   [9]     alert_kind     Call: the key pressed, 1..6 (1 = Emergency, always). What keys 2..6
 *                          mean is set per floor on the dashboard (Update 11); the defaults are
 *                          2=Nurse, 3=Food, 4=Cleaner, 5 and 6 unassigned.
 *   [10:11] battery_mv     Battery voltage in millivolts
 *   [12:13] reserved_rssi  Reserved for relay-injected RSSI or future use
 */
struct __attribute__((packed)) CareConnectPacket {
    uint8_t  version;         ///< Protocol version (always 1)
    uint8_t  type;            ///< 1=Alert, 2=ACK, 3=Heartbeat
    uint16_t source_id;       ///< Originating device ID
    uint16_t dest_id;         ///< Destination device ID
    uint16_t msg_no;          ///< Message sequence number
    uint8_t  hops_flags;      ///< bits[0:3] = hops, bit[7] = backup
    uint8_t  alert_kind;      ///< Key 1..6 (1=Emergency); status kinds 16..18
    uint16_t battery_mv;      ///< Battery voltage in mV
    uint16_t reserved_rssi;   ///< Reserved / RSSI injected by relay
};

static_assert(sizeof(CareConnectPacket) == 14, "CareConnectPacket must be exactly 14 bytes");

/*
 * How each frame type uses the fields. Every hop happens on one floor channel.
 *
 * ALERT      patient -> relay     source=patient  dest=0x0100  msg=patient counter  hops=0
 *                                 kind  batt=patient battery
 * ACK        relay -> patient     source=relay    dest=patient msg=echoed           kind echoed
 *                                 reserved=RSSI the relay measured
 * HEARTBEAT  relay -> upstream    source=relay    dest=upstream msg=relay counter
 *                                 kind=forward-queue depth   reserved=open calls on the relay screen
 *                                 batt=relay uptime in minutes
 * FWD        relay -> upstream    source=PATIENT (origin)    dest=upstream (hub 0x0100 or a parent relay)
 *                                 msg=patient counter  hops>=1  kind  batt=patient battery
 *                                 reserved=ID of the floor relay that heard the patient
 * FWD_ACK    upstream -> relay    source=upstream dest=PATIENT (origin)  msg=patient counter
 *                                 reserved=floor relay ID.  Sent only after the alert is stored.
 *                                 Any relay holding (origin, msg) in its queue drops it.
 * HB_ACK     upstream -> relay    source=upstream dest=relay   msg=echoed heartbeat counter
 * CLEAR      hub -> relay         source=hub      dest=relay   msg=hub counter
 *                                 reserved=patient ID  kind (0 = clear the whole list)
 * CLEAR_ACK  relay -> hub         source=relay    dest=hub     msg=echoed CLEAR counter
 * CHECKIN    patient -> relay     source=patient  dest=0x0100  msg=patient counter  hops=0
 *                                 kind=check-in flags (CC_CHECKIN_LOW_BATT, CC_CHECKIN_STUCK_KEY + key)
 *                                 batt=patient battery
 *                                 The relay ACKs it like an alert, but it is not a call.
 *            ALERT and CHECKIN carry the button's key-label version in reserved (0 = none yet).
 *
 * Key labels (Update 11). A LABEL frame is 14 bytes longer than the others: the packet is
 * followed by a CcLabel (icon, flags, name) before the signature trailer (see cc_secure.h).
 * LABEL      hub -> relay         source=hub      dest=relay   msg=delivery counter
 *                                 kind=key 1..6  batt=label-set version  + CcLabel
 * LABEL_ACK  relay -> hub         source=relay    dest=hub     msg=echoed  kind=key  batt=version
 * LABEL      relay -> patient     source=relay    dest=patient msg=label-set version
 *                                 kind=key 1..6  batt=label-set version  + CcLabel
 *            Sent straight after the relay's ACK when the button's version is older than the
 *            relay's. That ACK has CC_FLAG_LABELS set and the number of LABEL frames that follow
 *            in the low nibble of hops_flags. The button saves them and reports the new version
 *            with its next frame; there is no LABEL_ACK on the floor.
 *
 * Button status, relay -> hub: a FWD frame whose kind is CC_BTN_OK / CC_BTN_MISSING /
 * CC_BTN_LOW_BATT / CC_BTN_STUCK_KEY instead of a call kind. source=button, msg=relay event counter,
 * batt=button battery, reserved=relay. It goes through the same queue and FWD_ACK as a call.
 * A CLEAR with kind CC_BTN_MISSING tells the relay to forget that button.
 */

// --- Packet type constants ---
constexpr uint8_t CC_PKT_VERSION    = 1;
constexpr uint8_t CC_TYPE_ALERT     = 1;
constexpr uint8_t CC_TYPE_ACK       = 2;
constexpr uint8_t CC_TYPE_HEARTBEAT = 3;
constexpr uint8_t CC_TYPE_FWD       = 4;
constexpr uint8_t CC_TYPE_FWD_ACK   = 5;
constexpr uint8_t CC_TYPE_HB_ACK    = 6;
constexpr uint8_t CC_TYPE_CLEAR     = 7;
constexpr uint8_t CC_TYPE_CLEAR_ACK = 8;
constexpr uint8_t CC_TYPE_CHECKIN   = 9;
constexpr uint8_t CC_TYPE_LABEL     = 10;
constexpr uint8_t CC_TYPE_LABEL_ACK = 11;

// --- Alert kind constants: the key pressed ---
constexpr uint8_t CC_ALERT_EMERGENCY = 1;   ///< Key 1. Always EMERGENCY; the dashboard cannot change it.
constexpr uint8_t CC_ALERT_NURSE     = 2;   ///< Key 2 (default meaning)
constexpr uint8_t CC_ALERT_FOOD      = 3;   ///< Key 3 (default meaning)
constexpr uint8_t CC_ALERT_CLEANER   = 4;   ///< Key 4 (default meaning)
constexpr uint8_t CC_KEY_5           = 5;   ///< Key 5 (unassigned until set on the dashboard)
constexpr uint8_t CC_KEY_6           = 6;   ///< Key 6 (unassigned until set on the dashboard)
constexpr uint8_t CC_KEYS            = 6;

// --- Button status kinds (relay -> hub, in a FWD frame) ---
constexpr uint8_t CC_BTN_OK       = 16;   ///< Button heard (first time, back again, or battery changed)
constexpr uint8_t CC_BTN_MISSING  = 17;   ///< No check-in for the relay's missing time
constexpr uint8_t CC_BTN_LOW_BATT = 18;   ///< Button heard, battery below its low limit
constexpr uint8_t CC_BTN_STUCK_KEY = 19;  ///< A key line stays HIGH with nothing pressed: the button ignores
                                          ///< that key until it reads LOW again (stuck switch, short, flux)

// --- CHECKIN flags (in alert_kind) ---
constexpr uint8_t CC_CHECKIN_LOW_BATT  = 0x01;
constexpr uint8_t CC_CHECKIN_STUCK_KEY = 0x02;  ///< A key is stuck HIGH; its number (1..6) is in bits 4..6
constexpr uint8_t CC_CHECKIN_KEY_SHIFT = 4;

inline bool cc_is_call_kind(uint8_t kind) {
    return kind >= CC_ALERT_EMERGENCY && kind <= CC_KEYS;
}

inline bool cc_is_button_status_kind(uint8_t kind) {
    return kind >= CC_BTN_OK && kind <= CC_BTN_STUCK_KEY;
}

// Short uppercase label for logs and the OLED (max 9 chars, fits the big font)
inline const char* cc_alert_kind_name(uint8_t alert_kind) {
    switch (alert_kind) {
        case CC_ALERT_EMERGENCY: return "EMERGENCY";
        case CC_ALERT_NURSE:     return "NURSE";
        case CC_ALERT_FOOD:      return "FOOD";
        case CC_ALERT_CLEANER:   return "CLEANER";
        case CC_KEY_5:           return "KEY 5";
        case CC_KEY_6:           return "KEY 6";
        case CC_BTN_OK:          return "BTN OK";
        case CC_BTN_MISSING:     return "NO SIGNAL";
        case CC_BTN_LOW_BATT:    return "LOW BATT";
        case CC_BTN_STUCK_KEY:   return "STUCK KEY";
        default:                 return "UNKNOWN";
    }
}

// --- Well-known device IDs ---
constexpr uint16_t CC_DEST_GATEWAY = 0x0100;   ///< The hub (its LoRa radio on the Pi)
constexpr uint16_t CC_HUB_ID       = CC_DEST_GATEWAY;

// --- hops_flags bits ---
constexpr uint8_t CC_FLAG_POLL    = 0x10;   ///< HEARTBEAT: the relay hears the hub only right after its own
                                            ///< messages (hub link on another SF or channel)
constexpr uint8_t CC_FLAG_LISTEN  = 0x20;   ///< HEARTBEAT: the relay is listening now for an HB_ACK or CLEARs
constexpr uint8_t CC_FLAG_ACK_REQ = 0x40;   ///< HEARTBEAT: the sender wants an HB_ACK back
constexpr uint8_t CC_FLAG_BACKUP  = 0x80;   ///< ALERT/FWD: the button's own relay did not answer, so it
                                            ///< used a neighbouring floor's channel
constexpr uint8_t CC_FLAG_LABELS  = 0x10;   ///< ACK to a patient: LABEL frames follow (count in the low nibble)

// --- Key labels (LABEL frames, Update 11) ---
constexpr size_t  CC_LABEL_TEXT_LEN = 12;       ///< Name bytes (UTF-8, zero padded; the OLED shows ASCII)
constexpr uint8_t CC_LABEL_ENABLED  = 0x01;     ///< The key is in use (an unused key still sends a call)
constexpr uint8_t CC_LABEL_URGENT   = 0x02;     ///< Urgent: emergency-style buzzer and fast retries

/** @brief The extra bytes of a LABEL frame: what one key means. */
struct __attribute__((packed)) CcLabel {
    uint8_t icon;                       ///< Icon number (0 = none); drawn by screens that have icons
    uint8_t flags;                      ///< CC_LABEL_*
    char    text[CC_LABEL_TEXT_LEN];    ///< Name, not necessarily zero terminated when 12 long
};
static_assert(sizeof(CcLabel) == 14, "CcLabel must be exactly 14 bytes");

// Icon numbers (the same list is in the Pi dashboard, hub/careconnect_hub.py ICONS)
constexpr uint8_t CC_ICON_NONE   = 0;
constexpr uint8_t CC_ICON_SOS    = 1;
constexpr uint8_t CC_ICON_NURSE  = 2;
constexpr uint8_t CC_ICON_FOOD   = 3;
constexpr uint8_t CC_ICON_CLEAN  = 4;
constexpr uint8_t CC_ICON_WATER  = 5;
constexpr uint8_t CC_ICON_TOILET = 6;
constexpr uint8_t CC_ICON_PAIN   = 7;
constexpr uint8_t CC_ICON_BED    = 8;
constexpr uint8_t CC_ICON_LIGHT  = 9;
constexpr uint8_t CC_ICON_PHONE  = 10;
constexpr uint8_t CC_ICON_PILL   = 11;
constexpr uint8_t CC_ICON_HELP   = 12;
constexpr uint8_t CC_ICON_COUNT  = 13;

/** @brief What all six keys of a floor mean, as saved on relays and buttons. keys[0] = key 1. */
struct CcLabelSet {
    uint16_t version;       ///< 0 = the built-in defaults below (never sent by the Pi)
    CcLabel  keys[CC_KEYS];
};

inline void cc_label_make(CcLabel *l, uint8_t icon, uint8_t flags, const char *text) {
    l->icon  = icon;
    l->flags = flags;
    for (size_t i = 0; i < CC_LABEL_TEXT_LEN; ++i) {
        l->text[i] = *text ? *text++ : '\0';
    }
}

/** @brief Factory meaning of the keys: the Phase 1 four, keys 5 and 6 not set up. */
inline void cc_label_defaults(CcLabelSet *set) {
    set->version = 0;
    cc_label_make(&set->keys[0], CC_ICON_SOS,   CC_LABEL_ENABLED | CC_LABEL_URGENT, "EMERGENCY");
    cc_label_make(&set->keys[1], CC_ICON_NURSE, CC_LABEL_ENABLED, "NURSE");
    cc_label_make(&set->keys[2], CC_ICON_FOOD,  CC_LABEL_ENABLED, "FOOD");
    cc_label_make(&set->keys[3], CC_ICON_CLEAN, CC_LABEL_ENABLED, "CLEANER");
    cc_label_make(&set->keys[4], CC_ICON_NONE,  0, "KEY 5");
    cc_label_make(&set->keys[5], CC_ICON_NONE,  0, "KEY 6");
}

/**
 * @brief The key's name as a C string, ASCII only (other bytes become '?'), for logs and OLEDs.
 * Falls back to "KEY n" when the name is empty.
 */
inline const char *cc_label_text(const CcLabel &l, uint8_t key, char out[CC_LABEL_TEXT_LEN + 1]) {
    size_t n = 0;
    for (; n < CC_LABEL_TEXT_LEN && l.text[n] != '\0'; ++n) {
        const char c = l.text[n];
        out[n] = (c >= 0x20 && c <= 0x7E) ? c : '?';
    }
    out[n] = '\0';
    if (n == 0) {
        out[0] = 'K'; out[1] = 'E'; out[2] = 'Y'; out[3] = ' ';
        out[4] = static_cast<char>('0' + (key % 10)); out[5] = '\0';
    }
    return out;
}

// --- hops_flags helpers ---
inline uint8_t cc_get_hops(uint8_t hops_flags) {
    return hops_flags & 0x0F;
}

inline uint8_t cc_set_hops(uint8_t hops_flags, uint8_t hops) {
    return (hops_flags & 0xF0) | (hops & 0x0F);
}

inline uint8_t cc_inc_hops(uint8_t hops_flags) {
    uint8_t h = cc_get_hops(hops_flags);
    if (h < 15) h++;
    return cc_set_hops(hops_flags, h);
}

