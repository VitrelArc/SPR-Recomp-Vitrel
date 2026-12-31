// nn::nfp, the amiibo reader. A figure is a dump the player made of their own amiibo: a .bin file in the amiibo folder
// next to the executable, chosen in the Controls tab (TOTK_AMIIBO=<file name>). Without a choice there is no reader, as
// before.
//
// Splatoon Raiders only reads: it takes the tag's UID (GetTagInfo) and the figure's model (GetModelInfo), both of which
// a tag stores unencrypted, so no amiibo key is involved. The owner's name and Mii are encrypted: GetRegisterInfo answers
// that the figure is not registered, which the game accepts. Nothing is ever written to a dump.
//
// After a read the game waits until the figure is taken off the reader, so one StartDetection is one tap: the figure
// arrives after ARRIVE_NS and leaves TOUCH_NS later. Choosing another figure meanwhile taps that one.
//
// The layout of a tag, the structures and the results follow Eden, src/core/hle/service/nfc/common/device.cpp and
// src/core/hle/service/nfp/nfp_types.h (as carried by Eglantine).
#include <stdio.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "ov.h"
#include "platform/platform.h"

#define NFP_RESULT(n) (0x73u | (n) << 9)
enum {
    R_DEVICE_NOT_FOUND = NFP_RESULT(64),
    R_WRONG_STATE = NFP_RESULT(73),
    R_TAG_REMOVED = NFP_RESULT(97),
    R_NOT_REGISTERED = NFP_RESULT(120),
};
enum { ST_INITIALIZED, ST_SEARCHING, ST_FOUND, ST_REMOVED, ST_MOUNTED };   // nn::nfp::DeviceState
enum {
    DUMP_MIN = 532,       // an NTAG215 without its password pages; 540 with them, some tools append a signature
    DUMP_MAX = 2048,
    MODEL_OFFSET = 0x54,
};
#define ARRIVE_NS 300000000ull
#define TOUCH_NS 1500000000ull

typedef struct {   // nn::nfp::TagInfo
    uint8_t uid[10], uid_length, pad0[0x15];
    uint32_t protocol, tag_type;
    uint8_t pad1[0x30];
} TagInfo;
typedef struct {   // nn::nfp::ModelInfo
    uint8_t character[2], variant, type;
    uint16_t model;
    uint8_t series, pad[0x39];
} ModelInfo;
typedef struct {   // nn::nfp::CommonInfo
    uint16_t year;
    uint8_t month, day;
    uint16_t write_counter;
    uint8_t version, pad0;
    uint32_t application_area_size;
    uint8_t pad1[0x34];
} CommonInfo;
_Static_assert(sizeof(TagInfo) == 0x58 && sizeof(ModelInfo) == 0x40 && sizeof(CommonInfo) == 0x40, "nfp ABI");

static PlatMutex lock = PLAT_MUTEX_INIT;
static volatile int32_t initialized;
static int state;
static uint64_t since;                  // when the detection started, or the figure arrived
static char tapped[PLAT_PATH_MAX];      // the file name last tried in this detection
static uint8_t tag[DUMP_MIN];

int ov_amiibo_dir(char *buf, size_t n) {
    char *cut = plat_exe_path(buf, n) ? plat_last_sep(buf) : NULL;
    if (!cut || (size_t)(cut - buf) + sizeof "/amiibo" > n) return 0;
    strcpy(cut, "/amiibo");
    return 1;
}

static const char *chosen(void) {
    const char *name = cfg_get("TOTK_AMIIBO");
    return name && *name ? name : NULL;
}

// Reads the dump `name` into tag; 0 with a log line when it is not an amiibo's.
static int load(const char *name) {
    char dir[PLAT_PATH_MAX * 3];
    if (strpbrk(name, "/\\:") || !ov_amiibo_dir(dir, sizeof dir)) {
        rt_log("nfp: \"%s\" is not a file name of the amiibo folder", name);
        return 0;
    }
    uint8_t d[DUMP_MAX + 1];
    int64_t got = plat_read_plain(dir, name, d, sizeof d);
    size_t n = got < 0 ? 0 : (size_t)got;
    // The UID's two check bytes (ISO 14443-3), the capability container every amiibo has, and an NTAG tag type.
    static const uint8_t cc[4] = {0xF1, 0x10, 0xFF, 0xEE};
    if (n < DUMP_MIN || n > DUMP_MAX || (0x88 ^ d[0] ^ d[1] ^ d[2]) != d[3] || (d[4] ^ d[5] ^ d[6] ^ d[7]) != d[8] ||
        memcmp(d + 12, cc, sizeof cc) || d[MODEL_OFFSET + 7] != 2) {
        rt_log("nfp: \"%s\" is not an amiibo dump (%zu bytes%s)", name, n, got < 0 ? ", not readable" : "");
        return 0;
    }
    memcpy(tag, d, sizeof tag);
    rt_log("nfp: \"%s\" is on the reader, model %02x%02x%02x%02x%02x%02x%02x", name, tag[MODEL_OFFSET],
           tag[MODEL_OFFSET + 1], tag[MODEL_OFFSET + 2], tag[MODEL_OFFSET + 3], tag[MODEL_OFFSET + 4],
           tag[MODEL_OFFSET + 5], tag[MODEL_OFFSET + 6]);
    return 1;
}

// The device's state now, lock held: time and the player's choice move the figure on and off the reader.
static int device_state(void) {
    uint64_t now = kern_now_ns();
    if ((state == ST_FOUND || state == ST_MOUNTED) && now - since >= TOUCH_NS) state = ST_REMOVED;
    const char *name = chosen();
    if ((state == ST_SEARCHING || state == ST_REMOVED) && now - since >= ARRIVE_NS && name && strcmp(name, tapped)) {
        snprintf(tapped, sizeof tapped, "%s", name);   // once: a file that is no dump is reported once too
        if (load(name)) state = ST_FOUND, since = now;
    }
    return state;
}

// Takes the lock for a call that needs the figure in state `want`; else the result to return, without the lock.
static uint32_t enter(int want) {
    plat_mutex_lock(&lock);
    int s = device_state();
    if (s == want) return 0;
    plat_mutex_unlock(&lock);
    return s == ST_REMOVED ? R_TAG_REMOVED : s == ST_INITIALIZED && !chosen() ? R_DEVICE_NOT_FOUND : R_WRONG_STATE;
}

static void ov_initialize(Cpu *c) { plat_xchg32(&initialized, 1); ret_x(c, 0); }
static void ov_finalize(Cpu *c) {
    plat_mutex_lock(&lock);
    state = ST_INITIALIZED;
    plat_mutex_unlock(&lock);
    plat_xchg32(&initialized, 0);
    ret_x(c, 0);
}
static void ov_state(Cpu *c) { ret_x(c, (uint64_t)initialized); }

// Result ListDevices(DeviceHandle *out, int *count, int max): the one controller's reader
static void ov_list(Cpu *c) {
    uint64_t *out = arg_p(c, 0);
    int32_t *count = arg_p(c, 1);
    int n = chosen() && out && (int32_t)arg_x(c, 2) > 0;
    if (n) *out = 1;
    if (count) *count = n;
    ret_x(c, n ? 0 : R_DEVICE_NOT_FOUND);
}
// Result AttachAvailabilityChangeEvent(os::SystemEventType *event)
static void ov_availability(Cpu *c) {
    uint64_t ev = arg_x(c, 0);
    if (!ev) rt_fatal("nn::nfp::AttachAvailabilityChangeEvent: null event");
    kern_bind_system_event(c, ev, 0);
    ret_x(c, 0);
}
// Result AttachActivateEvent / AttachDeactivateEvent(os::SystemEventType *, const DeviceHandle &): Raiders polls the
// state and imports neither. The calls that write to a tag or open the system's amiibo settings answer the same, as no
// command Raiders starts reaches them
static void ov_no_device(Cpu *c) { ret_x(c, R_DEVICE_NOT_FOUND); }

// Result GetNpadId(uint *out, const DeviceHandle &)
static void ov_npad_id(Cpu *c) {
    uint32_t *out = arg_p(c, 0);
    if (!chosen() || !out) { ret_x(c, R_DEVICE_NOT_FOUND); return; }
    *out = ov_handheld() ? 0x20 : 0;
    ret_x(c, 0);
}
// DeviceState GetDeviceState(const DeviceHandle &)
static void ov_device_state(Cpu *c) {
    plat_mutex_lock(&lock);
    int s = device_state();
    plat_mutex_unlock(&lock);
    ret_x(c, (uint64_t)s);
}
// Result StartDetection(const DeviceHandle &)
static void ov_start(Cpu *c) {
    if (!chosen()) { ret_x(c, R_DEVICE_NOT_FOUND); return; }
    plat_mutex_lock(&lock);
    int ok = state == ST_INITIALIZED || state == ST_REMOVED;
    if (ok) state = ST_SEARCHING, since = kern_now_ns(), tapped[0] = 0;
    plat_mutex_unlock(&lock);
    ret_x(c, ok ? 0 : R_WRONG_STATE);
}
// Result StopDetection(const DeviceHandle &)
static void ov_stop(Cpu *c) {
    plat_mutex_lock(&lock);
    uint32_t r = state == ST_INITIALIZED && !chosen() ? R_DEVICE_NOT_FOUND : 0;
    state = ST_INITIALIZED;
    plat_mutex_unlock(&lock);
    ret_x(c, r);
}
// Result Mount(const DeviceHandle &, ModelType, MountTarget)
static void ov_mount(Cpu *c) {
    uint32_t r = enter(ST_FOUND);
    if (!r) {
        state = ST_MOUNTED;
        plat_mutex_unlock(&lock);
    }
    ret_x(c, r);
}
// Result GetTagInfo(TagInfo *, const DeviceHandle &): also once mounted
static void ov_tag_info(Cpu *c) {
    TagInfo *out = arg_p(c, 0);
    uint32_t r = enter(ST_FOUND);
    if (r == R_WRONG_STATE) r = enter(ST_MOUNTED);
    if (!r) {
        *out = (TagInfo){.uid_length = 7, .protocol = 1, .tag_type = 2};   // ISO 14443A, type 2 (NTAG)
        memcpy(out->uid, tag, 3);          // tag[3] is a check byte
        memcpy(out->uid + 3, tag + 4, 4);
        plat_mutex_unlock(&lock);
    }
    ret_x(c, r);
}
// Result GetModelInfo(ModelInfo *, const DeviceHandle &)
static void ov_model_info(Cpu *c) {
    ModelInfo *out = arg_p(c, 0);
    uint32_t r = enter(ST_MOUNTED);
    if (!r) {
        const uint8_t *m = tag + MODEL_OFFSET;   // the model number is big-endian on the tag
        *out = (ModelInfo){{m[0], m[1]}, m[2], m[3], (uint16_t)(m[4] << 8 | m[5]), m[6], {0}};
        plat_mutex_unlock(&lock);
    }
    ret_x(c, r);
}
// Result GetRegisterInfo(RegisterInfo *, const DeviceHandle &)
static void ov_register_info(Cpu *c) {
    uint32_t r = enter(ST_MOUNTED);
    if (!r) {
        plat_mutex_unlock(&lock);
        r = R_NOT_REGISTERED;
    }
    ret_x(c, r);
}
// Result GetCommonInfo(CommonInfo *, const DeviceHandle &): the date is encrypted, so the first one a tag can hold
static void ov_common_info(Cpu *c) {
    CommonInfo *out = arg_p(c, 0);
    uint32_t r = enter(ST_MOUNTED);
    if (!r) {
        *out = (CommonInfo){.year = 2000, .month = 1, .day = 1, .application_area_size = 0xD8};
        plat_mutex_unlock(&lock);
    }
    ret_x(c, r);
}

HOST_OVERRIDE("_ZN2nn3nfp10InitializeEv", ov_initialize);
HOST_OVERRIDE("_ZN2nn3nfp8FinalizeEv", ov_finalize);
HOST_OVERRIDE("_ZN2nn3nfp8GetStateEv", ov_state);
HOST_OVERRIDE("_ZN2nn3nfp11ListDevicesEPNS0_12DeviceHandleEPii", ov_list);
HOST_OVERRIDE("_ZN2nn3nfp29AttachAvailabilityChangeEventEPNS_2os15SystemEventTypeE", ov_availability);
HOST_OVERRIDE("_ZN2nn3nfp14GetDeviceStateERKNS0_12DeviceHandleE", ov_device_state);
HOST_OVERRIDE("_ZN2nn3nfp5MountERKNS0_12DeviceHandleENS0_9ModelTypeENS0_11MountTargetE", ov_mount);
HOST_OVERRIDE("_ZN2nn3nfp9GetNpadIdEPjRKNS0_12DeviceHandleE", ov_npad_id);
HOST_OVERRIDE("_ZN2nn3nfp19AttachActivateEventEPNS_2os15SystemEventTypeERKNS0_12DeviceHandleE", ov_no_device);
HOST_OVERRIDE("_ZN2nn3nfp21AttachDeactivateEventEPNS_2os15SystemEventTypeERKNS0_12DeviceHandleE", ov_no_device);
HOST_OVERRIDE("_ZN2nn3nfp14StartDetectionERKNS0_12DeviceHandleE", ov_start);
HOST_OVERRIDE("_ZN2nn3nfp13StopDetectionERKNS0_12DeviceHandleE", ov_stop);
HOST_OVERRIDE("_ZN2nn3nfp10GetTagInfoEPNS0_7TagInfoERKNS0_12DeviceHandleE", ov_tag_info);
HOST_OVERRIDE("_ZN2nn3nfp12GetModelInfoEPNS0_9ModelInfoERKNS0_12DeviceHandleE", ov_model_info);
HOST_OVERRIDE("_ZN2nn3nfp15GetRegisterInfoEPNS0_12RegisterInfoERKNS0_12DeviceHandleE", ov_register_info);
HOST_OVERRIDE("_ZN2nn3nfp13GetCommonInfoEPNS0_10CommonInfoERKNS0_12DeviceHandleE", ov_common_info);
HOST_OVERRIDE("_ZN2nn3nfp18GetApplicationAreaEPvPmRKNS0_12DeviceHandleEm", ov_no_device);
HOST_OVERRIDE("_ZN2nn3nfp18SetApplicationAreaERKNS0_12DeviceHandleEPKvm", ov_no_device);
HOST_OVERRIDE("_ZN2nn3nfp19OpenApplicationAreaERKNS0_12DeviceHandleEj", ov_no_device);
HOST_OVERRIDE("_ZN2nn3nfp21CreateApplicationAreaERKNS0_12DeviceHandleERKNS0_25ApplicationAreaCreateInfoE", ov_no_device);
HOST_OVERRIDE("_ZN2nn3nfp23RecreateApplicationAreaERKNS0_12DeviceHandleERKNS0_25ApplicationAreaCreateInfoE", ov_no_device);
HOST_OVERRIDE("_ZN2nn3nfp5FlushERKNS0_12DeviceHandleE", ov_no_device);
HOST_OVERRIDE("_ZN2nn3nfp13StartRestorerEPNS0_12DeviceHandleERKNS0_24AmiiboSettingsStartParamERKNS0_7TagInfoE", ov_no_device);
HOST_OVERRIDE("_ZN2nn3nfp19StartGameDataEraserEPNS0_12DeviceHandleERKNS0_24AmiiboSettingsStartParamERKNS0_7TagInfoE", ov_no_device);
HOST_OVERRIDE("_ZN2nn3nfp29StartNicknameAndOwnerSettingsEPNS0_12DeviceHandleEPbPNS0_12RegisterInfoERKNS0_24AmiiboSettingsStartParamERKNS0_7TagInfoE", ov_no_device);
HOST_OVERRIDE("_ZN2nn3nfp29StartNicknameAndOwnerSettingsEPNS0_12DeviceHandleEPbPNS0_12RegisterInfoERKNS0_24AmiiboSettingsStartParamERKNS0_7TagInfoERKS4_", ov_no_device);
