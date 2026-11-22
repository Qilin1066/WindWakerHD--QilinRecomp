// The libraries for what this port doesn't have: the network (nn_ac,
// nsysnet, nlibcurl), the Nintendo Network account (nn_act), SpotPass
// (nn_boss), Miiverse (nn_olv: the game's Tingle Bottles), the Wii Remotes
// (padscore), the system's own applications (sysapp), the error viewer
// (erreula), the software keyboard (swkbd), and the GamePad's headphone
// socket (vpadbase).
//
// Each answers as the console does with no network, no Nintendo Network ID,
// no Wii Remote and nothing in the headphone socket: the game has paths for
// all of these, since a player can be in any of those states. Starting
// something that would need them (a connection, a Miiverse post, the system
// settings) fails the way it would offline, and is logged.
//
// Results are nn::Result values: success is 0 or positive; a failure is the
// level in bits 29-31, the module in bits 20-28 and a description.
#include <bit>
#include <cstring>
#include <mutex>
#include <string>

#include "cafe.hpp"
#include "input.hpp"
#include "kernel.hpp"
#include "keyboard.hpp"
#include "qilin/rt/system.hpp"

namespace windwaker {

using namespace qilin;

namespace {

constexpr uint32_t result_failure(uint32_t module, uint32_t description) {
    constexpr uint32_t kLevelStatus = 5;  // LEVEL_STATUS (-3), in three bits
    return kLevelStatus << 29 | (module & 0x1FF) << 20 | (description & 0xFFFFF);
}
constexpr uint32_t kOk = 0;
constexpr uint32_t kModuleBoss = 2, kModuleAc = 13, kModuleOlv = 17;
// The descriptions are the runtime's: none of them is shown as such.
constexpr uint32_t kNotConnected = result_failure(kModuleAc, 1),
                   kNoSpotPass = result_failure(kModuleBoss, 1), kNoMiiverse = result_failure(kModuleOlv, 1);

void ok(rt::Cpu& c) { c.r[3] = kOk; }
void zero(rt::Cpu& c) { c.r[3] = 0; }
void keep_this(rt::Cpu&) {}  // a constructor: returns `this`, in r3 already
void nothing(rt::Cpu&) {}

// ---------------------------------------------------------------- nn_act: the account

// The player is account slot 1, with no Nintendo Network ID linked.
void act_GetSlotNo(rt::Cpu& c) { c.r[3] = 1; }
void act_GetPrincipalId(rt::Cpu& c) { c.r[3] = 0; }  // no NNID
// Result GetParentalControlSlotNoEx(uint8_t* out, uint8_t slot): the slot whose
// parental controls apply: its own.
void act_GetParentalControlSlotNoEx(rt::Cpu& c) {
    if (c.r[3]) rt::poke8(c.r[3], static_cast<uint8_t>(c.r[4] ? c.r[4] : 1));
    c.r[3] = kOk;
}

// ---------------------------------------------------------------- nn_ac: the connection

void ac_Connect(rt::Cpu& c) {
    rt::log("nn::ac::Connect: no network here");
    c.r[3] = kNotConnected;
}
// Result GetLastErrorCode(uint32_t*): the code the console's error viewer shows.
void ac_GetLastErrorCode(rt::Cpu& c) {
    if (c.r[3]) rt::poke32(c.r[3], 1030000);  // the runtime's: "no connection set up"
    c.r[3] = kOk;
}

// ---------------------------------------------------------------- nlibcurl

// CURLcode curl_global_init_mem(long flags, malloc, free, realloc, strdup, calloc)
void curl_global_init_mem(rt::Cpu& c) { c.r[3] = 0; }  // CURLE_OK: nothing to set up

// ---------------------------------------------------------------- nn_boss: SpotPass

void boss_Initialize(rt::Cpu& c) { c.r[3] = kOk; }
void boss_IsInitialized(rt::Cpu& c) { c.r[3] = 1; }
// Task::Initialize(const char* id, uint32_t): fine; registering it isn't.
void boss_Register(rt::Cpu& c) {
    rt::log("nn::boss::Task::Register: no SpotPass here");
    c.r[3] = kNoSpotPass;
}
void boss_IsRegistered(rt::Cpu& c) { c.r[3] = 0; }
void boss_StartScheduling(rt::Cpu& c) { c.r[3] = kNoSpotPass; }

// ---------------------------------------------------------------- nn_olv: Miiverse

void olv_Initialize(rt::Cpu& c) {
    rt::log("nn::olv::Initialize: no Miiverse here (the Tingle Bottles can't be sent or found)");
    c.r[3] = kNoMiiverse;
}
void olv_IsInitialized(rt::Cpu& c) { c.r[3] = 0; }
void olv_fails(rt::Cpu& c) { c.r[3] = kNoMiiverse; }
// uint32_t GetErrorCode(const nn::Result&): the code the error viewer would show.
void olv_GetErrorCode(rt::Cpu& c) { c.r[3] = 1159999; }  // the runtime's: "not available"
// Getters of downloaded posts: there are none, so nothing to get.
void olv_none(rt::Cpu& c) {
    c.r[3] = 0;
    c.r[4] = 0;
}

// ---------------------------------------------------------------- padscore: the Wii Remotes

// With Settings::controller pro, a Wii U Pro Controller on channel 0, fed by
// the player's controls (input.cpp's pro_buttons); nothing on the others.
// Layouts and values are wut's (zlib licence): KPADStatus is 0xF0 bytes, its
// extension type at 0x5C and error at 0x5D, the Pro Controller's hold,
// trigger and release at 0x60, 0x64, 0x68, its sticks at 0x6C and 0x74
// (floats, -1 to 1, y up), charging 0x7C, wired 0x80; the game reads these.
constexpr uint32_t kNoController = static_cast<uint32_t>(-1);  // WPAD_ERROR_NO_CONTROLLER
constexpr uint32_t kExtPro = 0x1F, kExtNotFound = 0xFD;      // WPAD_EXT_PRO_CONTROLLER, _DEV_NOT_FOUND
constexpr int32_t kKpadOk = 0, kKpadInvalidController = -2;   // KPAD_ERROR_OK, _INVALID_CONTROLLER
constexpr uint32_t kKpadStatusSize = 0xF0;
bool pro_on(uint32_t chan) { return chan == 0 && controller() == Controller::pro; }
std::mutex g_kpad_mutex;
uint32_t g_pro_previous = 0;  // the buttons the last read gave held

// int32_t WPADProbe(WPADChan, WPADExtensionType*)
void WPADProbe(rt::Cpu& c) {
    const bool on = pro_on(c.r[3]);
    if (c.r[4]) rt::poke32(c.r[4], on ? kExtPro : kExtNotFound);
    c.r[3] = on ? 0 : kNoController;
}
// uint32_t KPADReadEx(KPADChan, KPADStatus*, uint32_t count, KPADError*): the
// newest sample, one, for the Pro Controller; none (an invalid controller) elsewhere.
void KPADReadEx(rt::Cpu& c) {
    const uint32_t chan = c.r[3], out = c.r[4], count = c.r[5], error = c.r[6];
    if (!pro_on(chan) || count == 0) {
        if (error) rt::poke32(error, static_cast<uint32_t>(pro_on(chan) ? kKpadOk : kKpadInvalidController));
        c.r[3] = 0;
        return;
    }
    if (!rt::mapped(out, kKpadStatusSize)) rt::fatal(&c, "KPADReadEx into %08X, which isn't memory", out);
    const GamePadInput in = gamepad();
    const uint32_t hold = pro_buttons(in);
    uint32_t previous;
    {
        const std::lock_guard g(g_kpad_mutex);
        previous = g_pro_previous;
        g_pro_previous = hold;
    }
    const auto put_float = [](uint32_t a, float v) { rt::poke32(a, std::bit_cast<uint32_t>(v)); };
    std::memset(rt::guest_ptr(out), 0, kKpadStatusSize);
    rt::poke8(out + 0x5C, kExtPro);
    rt::poke8(out + 0x5D, 0);
    rt::poke32(out + 0x60, hold);
    rt::poke32(out + 0x64, hold & ~previous);
    rt::poke32(out + 0x68, previous & ~hold);
    put_float(out + 0x6C, in.lx), put_float(out + 0x70, in.ly);
    put_float(out + 0x74, in.rx), put_float(out + 0x78, in.ry);
    rt::poke32(out + 0x7C, 0);  // not charging
    rt::poke32(out + 0x80, 0);  // wireless
    if (error) rt::poke32(error, static_cast<uint32_t>(kKpadOk));
    c.r[3] = 1;
}
// void WPADControlMotor(WPADChan, BOOL): the Pro Controller's rumble, on the player's controller.
void WPADControlMotor(rt::Cpu& c) {
    if (pro_on(c.r[3])) set_rumble(c.r[4] != 0);
}
// uint32_t KPADGetMplsWorkSize(void): the MotionPlus work area a program gives
// KPADSetMplsWorkarea; with no remotes it's never touched.
void KPADGetMplsWorkSize(rt::Cpu& c) { c.r[3] = 0x5FE0; }
void no_controller(rt::Cpu& c) { c.r[3] = kNoController; }
// uint8_t WPADGetBatteryLevel(WPADChan): full (4) for the Pro Controller.
void WPADGetBatteryLevel(rt::Cpu& c) { c.r[3] = pro_on(c.r[3]) ? 4 : 0; }

// ---------------------------------------------------------------- sysapp, vpadbase

// Starting the system's own applications: there are none here.
void SYSLaunchSettings(rt::Cpu& c) {
    rt::log("SYSLaunchSettings: the console's System Settings aren't here");
    c.r[3] = 0;
}
void SYSLaunchAccount(rt::Cpu& c) {
    rt::log("SYSLaunchAccount: the console's account settings aren't here");
    c.r[3] = 0;
}
// int32_t VPADBASEGetHeadphoneStatus(VPADChan): nothing plugged in.
void VPADBASEGetHeadphoneStatus(rt::Cpu& c) { c.r[3] = 0; }

// ---------------------------------------------------------------- erreula: the error viewer

// The console's error viewer draws a dialog over the game for an error code
// or message. There's none here: it stays hidden, and a program that asks
// for it to appear is stopped, with the error, so nothing is hidden from the
// player either. The "HOME Menu isn't available" sign is only noted.
// AppearArg (wut's layout): the type at 0x00, the error code at 0x10, the
// message (UTF-16, big-endian, or null) at 0x18.
void ErrEulaAppearError(rt::Cpu& c) {
    const uint32_t arg = c.r[3];
    std::string message;
    if (const uint32_t m = rt::peek32(arg + 0x18))
        for (uint32_t i = 0; i < 200; ++i) {
            const uint16_t ch = rt::peek16(m + 2 * i);
            if (!ch) break;
            message += ch < 0x80 ? static_cast<char>(ch) : '?';
        }
    rt::fatal(&c, "the game shows the error viewer: type %u, error %u%s%s", rt::peek32(arg), rt::peek32(arg + 0x10),
              message.empty() ? "" : ": ", message.c_str());
}
void ErrEulaAppearHomeNixSign(rt::Cpu&) {
    static bool said = false;
    if (!said) rt::log("erreula: the game shows the \"HOME Menu isn't available\" sign (not drawn)");
    said = true;
}

// ---------------------------------------------------------------- swkbd: the software keyboard

// The console's keyboard is a library drawn over the game (naming Link,
// writing a Tingle Bottle). Here it's the player's own keyboard: the request
// goes to the window (keyboard.cpp), whose settings menu shows the text as
// it's typed; Enter is OK, Esc cancels. The game sees the input form
// visible (no fades) until it makes it disappear.
// AppearArg (wut's layout): the keyboard's settings (0xC0 bytes), then the
// input form's: the initial text at 0xC8, the hint at 0xCC, the most
// characters at 0xD0, password mode at 0xD4 (UTF-16 strings, or null).
constexpr uint32_t kTextUnits = 512;  // the game's longest text, and some
uint32_t g_swkbd_text = 0;            // the string GetInputFormString gives, in system memory
void one(rt::Cpu& c) { c.r[3] = 1; }
void SwkbdAppearInputForm(rt::Cpu& c) {
    const uint32_t arg = c.r[3];
    const uint32_t max = rt::peek32(arg + 0xD0);
    keyboard::open(keyboard::from_guest_utf16(rt::peek32(arg + 0xC8)), keyboard::from_guest_utf16(rt::peek32(arg + 0xCC)),
                   max > kTextUnits ? kTextUnits : max, rt::peek32(arg + 0xD4) != 0);
    rt::log("swkbd: the game asks for text (up to %u characters): on the keyboard, Enter to finish", max);
    c.r[3] = 1;
}
void log_receiver(const char* what, uint32_t r) {
    rt::log("swkbd: %s: receiver %08X %08X %08X %08X %08X %08X", what, rt::peek32(r), rt::peek32(r + 4), rt::peek32(r + 8),
            rt::peek32(r + 12), rt::peek32(r + 16), rt::peek32(r + 20));
}
// The keyboard alone (AppearKeyboard): the game draws the text itself, from
// the buffer its ReceiverArg names (0x04: UTF-16, 0x08: its size in units,
// the terminator's included). The keyboard writes the text there each Calc.
uint32_t g_receiver_text = 0, g_receiver_units = 0;
void SwkbdAppearKeyboard(rt::Cpu& c) {
    const uint32_t r = c.r[3] + 0xA8;
    log_receiver("the keyboard alone", r);
    if (const uint32_t obj = rt::peek32(r); obj && rt::mapped(obj, 4)) {
        const uint32_t vt = rt::peek32(obj);
        if (rt::mapped(vt, 64))
            rt::log("swkbd: receiver %08X, its table %08X: %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X", obj, vt,
                    rt::peek32(vt), rt::peek32(vt + 4), rt::peek32(vt + 8), rt::peek32(vt + 12), rt::peek32(vt + 16), rt::peek32(vt + 20),
                    rt::peek32(vt + 24), rt::peek32(vt + 28), rt::peek32(vt + 32), rt::peek32(vt + 36), rt::peek32(vt + 40),
                    rt::peek32(vt + 44));
    }
    g_receiver_text = rt::peek32(r + 4), g_receiver_units = rt::peek32(r + 8);
    const bool buffer = g_receiver_text && g_receiver_units > 1 && g_receiver_units <= kTextUnits &&
                        rt::mapped(g_receiver_text, 2 * g_receiver_units);
    if (!buffer) g_receiver_text = g_receiver_units = 0;
    keyboard::open(buffer ? keyboard::from_guest_utf16(g_receiver_text, g_receiver_units) : "", "", buffer ? g_receiver_units - 1 : kTextUnits, false);
    c.r[3] = 1;
}
void SwkbdCalc(rt::Cpu&) {
    if (g_receiver_text && keyboard::current().open) keyboard::to_guest_utf16(keyboard::text(), g_receiver_text, g_receiver_units - 1);
}
void SwkbdDisappear(rt::Cpu& c) {
    g_receiver_text = g_receiver_units = 0;
    keyboard::close();
    c.r[3] = 1;
}
// State: 0 hidden, 2 visible.
void SwkbdGetState(rt::Cpu& c) { c.r[3] = keyboard::current().open ? 2 : 0; }
// const char16_t* GetInputFormString(void): the text so far.
void SwkbdGetInputFormString(rt::Cpu& c) {
    if (!keyboard::current().open) {
        c.r[3] = 0;
        return;
    }
    if (!g_swkbd_text) g_swkbd_text = kernel::system_alloc(2 * (kTextUnits + 1), 4);
    keyboard::to_guest_utf16(keyboard::text(), g_swkbd_text, kTextUnits);
    c.r[3] = g_swkbd_text;
}
// void SetInputFormString(const char16_t*)
void SwkbdSetInputFormString(rt::Cpu& c) { keyboard::set_text(keyboard::from_guest_utf16(c.r[3])); }
// bool IsDecideOkButton(bool*), IsDecideCancelButton(bool*): decided, until it disappears.
void SwkbdIsDecideOk(rt::Cpu& c) {
    if (c.r[3]) rt::poke8(c.r[3], 0);
    c.r[3] = keyboard::current().open && keyboard::decision() == keyboard::Decision::Ok ? 1 : 0;
}
void SwkbdIsDecideCancel(rt::Cpu& c) {
    if (c.r[3]) rt::poke8(c.r[3], 0);
    c.r[3] = keyboard::current().open && keyboard::decision() == keyboard::Decision::Cancel ? 1 : 0;
}

const rt::NativeEntry kOffline[] = {
    {"nn_act", "Initialize__Q2_2nn3actFv", ok},
    {"nn_act", "Finalize__Q2_2nn3actFv", ok},
    {"nn_act", "GetSlotNo__Q2_2nn3actFv", act_GetSlotNo},
    {"nn_act", "GetPrincipalId__Q2_2nn3actFv", act_GetPrincipalId},
    {"nn_act", "GetParentalControlSlotNoEx__Q2_2nn3actFPUcUc", act_GetParentalControlSlotNoEx},

    {"nn_ac", "Initialize__Q2_2nn2acFv", ok},
    {"nn_ac", "Finalize__Q2_2nn2acFv", ok},
    {"nn_ac", "Connect__Q2_2nn2acFv", ac_Connect},
    {"nn_ac", "Close__Q2_2nn2acFv", ok},
    {"nn_ac", "GetLastErrorCode__Q2_2nn2acFPUi", ac_GetLastErrorCode},

    {"nsysnet", "socket_lib_init", zero},
    {"nsysnet", "socket_lib_finish", zero},
    {"nsysnet", "NSSLInit", zero},
    {"nsysnet", "NSSLFinish", zero},
    {"nlibcurl", "curl_global_init_mem", curl_global_init_mem},
    {"nlibcurl", "curl_global_cleanup", nothing},

    {"nn_boss", "Initialize__Q2_2nn4bossFv", boss_Initialize},
    {"nn_boss", "Finalize__Q2_2nn4bossFv", ok},
    {"nn_boss", "IsInitialized__Q2_2nn4bossFv", boss_IsInitialized},
    {"nn_boss", "__ct__Q3_2nn4boss4TaskFv", keep_this},
    {"nn_boss", "__dt__Q3_2nn4boss4TaskFv", nothing},
    {"nn_boss", "Initialize__Q3_2nn4boss4TaskFPCcUi", ok},
    {"nn_boss", "Register__Q3_2nn4boss4TaskFRQ3_2nn4boss11TaskSetting", boss_Register},
    {"nn_boss", "Unregister__Q3_2nn4boss4TaskFv", ok},
    {"nn_boss", "IsRegistered__Q3_2nn4boss4TaskCFv", boss_IsRegistered},
    {"nn_boss", "StartScheduling__Q3_2nn4boss4TaskFb", boss_StartScheduling},
    {"nn_boss", "__ct__Q3_2nn4boss17PlayReportSettingFv", keep_this},
    {"nn_boss", "__dt__Q3_2nn4boss17PlayReportSettingFv", nothing},
    {"nn_boss", "Initialize__Q3_2nn4boss17PlayReportSettingFPvUi", nothing},
    {"nn_boss", "Set__Q3_2nn4boss17PlayReportSettingFUiT1", zero},

    {"nn_olv", "Initialize__Q2_2nn3olvFPCQ3_2nn3olv15InitializeParam", olv_Initialize},
    {"nn_olv", "Finalize__Q2_2nn3olvFv", ok},
    {"nn_olv", "IsInitialized__Q2_2nn3olvFv", olv_IsInitialized},
    {"nn_olv", "Cancel__Q2_2nn3olvFv", ok},
    {"nn_olv", "GetErrorCode__Q2_2nn3olvFRCQ2_2nn6Result", olv_GetErrorCode},
    {"nn_olv", "GetResultByPostApp__Q2_2nn3olvFv", olv_fails},
    {"nn_olv", "DownloadPostDataList__Q2_2nn3olvFPQ3_2nn3olv19DownloadedTopicDataPQ3_2nn3olv18DownloadedPostDataPUiUiPCQ3_2nn3olv25DownloadPostDataListParam", olv_fails},
    {"nn_olv", "UploadPostDataByPostApp__Q2_2nn3olvFPCQ3_2nn3olv28UploadPostDataByPostAppParam", olv_fails},
    {"nn_olv", "UploadEmpathyToPostData__Q2_2nn3olvFPCQ3_2nn3olv28UploadEmpathyToPostDataParam", olv_fails},
    {"nn_olv", "StartPortalApp__Q2_2nn3olvFPCQ3_2nn3olv19StartPortalAppParam", olv_fails},
    {"nn_olv", "DownloadExternalImageData__Q3_2nn3olv18DownloadedDataBaseCFPvPUiUi", olv_fails},
    {"nn_olv", "GetAppData__Q3_2nn3olv18DownloadedDataBaseCFPUcPUiUi", olv_fails},
    {"nn_olv", "GetBodyMemo__Q3_2nn3olv18DownloadedDataBaseCFPUcPUiUi", olv_fails},
    {"nn_olv", "GetBodyText__Q3_2nn3olv18DownloadedDataBaseCFPwUi", olv_fails},
    {"nn_olv", "GetCommentCount__Q3_2nn3olv18DownloadedPostDataCFv", olv_none},
    {"nn_olv", "GetEmpathyCount__Q3_2nn3olv18DownloadedPostDataCFv", olv_none},
    {"nn_olv", "GetExternalImageDataSize__Q3_2nn3olv18DownloadedDataBaseCFv", olv_none},
    {"nn_olv", "GetMiiNickname__Q3_2nn3olv18DownloadedDataBaseCFv", olv_none},
    {"nn_olv", "GetPostDate__Q3_2nn3olv18DownloadedDataBaseCFv", olv_none},
    {"nn_olv", "GetPostId__Q3_2nn3olv18DownloadedDataBaseCFv", olv_none},
    {"nn_olv", "GetTopicTag__Q3_2nn3olv18DownloadedDataBaseCFv", olv_none},
    {"nn_olv", "GetUserPid__Q3_2nn3olv18DownloadedDataBaseCFv", olv_none},
    {"nn_olv", "TestFlags__Q3_2nn3olv18DownloadedDataBaseCFUi", olv_none},
    {"nn_olv", "SetAppData__Q3_2nn3olv15UploadParamBaseFPCUcUi", ok},
    {"nn_olv", "SetExternalImageData__Q3_2nn3olv15UploadParamBaseFPCUcUi", ok},
    {"nn_olv", "SetSearchKey__Q3_2nn3olv15UploadParamBaseFPCwUc", ok},
    {"nn_olv", "SetTopicTag__Q3_2nn3olv15UploadParamBaseFPCw", ok},
    {"nn_olv", "SetBodyTextMaxLength__Q3_2nn3olv28UploadPostDataByPostAppParamFUi", ok},
    {"nn_olv", "SetFlags__Q3_2nn3olv28UploadPostDataByPostAppParamFUi", ok},
    {"nn_olv", "SetFlags__Q3_2nn3olv25DownloadPostDataListParamFUi", ok},
    {"nn_olv", "SetPostDataMaxNum__Q3_2nn3olv25DownloadPostDataListParamFUi", ok},
    {"nn_olv", "SetSearchKey__Q3_2nn3olv25DownloadPostDataListParamFPCwUc", ok},
    {"nn_olv", "SetPostId__Q3_2nn3olv19StartPortalAppParamFPCc", ok},
    {"nn_olv", "SetUserPid__Q3_2nn3olv19StartPortalAppParamFUi", ok},
    {"nn_olv", "SetPostId__Q3_2nn3olv28UploadEmpathyToPostDataParamFPCc", ok},
    {"nn_olv", "SetReportTypes__Q3_2nn3olv6ReportFUi", nothing},
    {"nn_olv", "SetWork__Q3_2nn3olv15InitializeParamFPUcUi", ok},
    {"nn_olv", "__ct__Q3_2nn3olv15InitializeParamFv", keep_this},
    {"nn_olv", "__ct__Q3_2nn3olv18DownloadedPostDataFv", keep_this},
    {"nn_olv", "__ct__Q3_2nn3olv19DownloadedTopicDataFv", keep_this},
    {"nn_olv", "__ct__Q3_2nn3olv19StartPortalAppParamFv", keep_this},
    {"nn_olv", "__ct__Q3_2nn3olv25DownloadPostDataListParamFv", keep_this},
    {"nn_olv", "__ct__Q3_2nn3olv28UploadEmpathyToPostDataParamFv", keep_this},
    {"nn_olv", "__ct__Q3_2nn3olv28UploadPostDataByPostAppParamFv", keep_this},
    {"nn_olv", "__dt__Q3_2nn3olv15UploadParamBaseFv", nothing},
    {"nn_olv", "__dt__Q3_2nn3olv18DownloadedDataBaseFv", nothing},

    {"padscore", "WPADProbe", WPADProbe},
    {"padscore", "KPADReadEx", KPADReadEx},
    {"padscore", "KPADInitEx", nothing},
    {"padscore", "KPADGetMplsWorkSize", KPADGetMplsWorkSize},
    {"padscore", "KPADSetMplsWorkarea", nothing},
    {"padscore", "WPADEnableURCC", nothing},
    {"padscore", "WPADEnableWiiRemote", nothing},
    {"padscore", "WPADDisconnect", nothing},
    {"padscore", "WPADControlMotor", WPADControlMotor},
    {"padscore", "WPADControlSpeaker", no_controller},
    {"padscore", "WPADCanSendStreamData", zero},
    {"padscore", "WPADSendStreamData", no_controller},
    {"padscore", "WENCGetEncodeData", zero},
    {"padscore", "WPADGetBatteryLevel", WPADGetBatteryLevel},

    {"erreula", "ErrEulaCreate__3RplFPUcQ3_2nn7erreula10RegionTypeQ3_2nn7erreula8LangTypeP8FSClient", nothing},
    {"erreula", "ErrEulaDestroy__3RplFv", nothing},
    {"erreula", "ErrEulaCalc__3RplFRCQ3_2nn7erreula14ControllerInfo", nothing},
    {"erreula", "ErrEulaDrawTV__3RplFv", nothing},
    {"erreula", "ErrEulaDrawDRC__3RplFv", nothing},
    {"erreula", "ErrEulaChangeLang__3RplFQ3_2nn7erreula8LangType", nothing},
    {"erreula", "ErrEulaSetControllerRemo__3RplFQ3_2nn7erreula14ControllerType", nothing},
    {"erreula", "ErrEulaAppearError__3RplFRCQ3_2nn7erreula9AppearArg", ErrEulaAppearError},
    {"erreula", "ErrEulaDisappearError__3RplFv", nothing},
    {"erreula", "ErrEulaAppearHomeNixSign__3RplFRCQ3_2nn7erreula14HomeNixSignArg", ErrEulaAppearHomeNixSign},
    {"erreula", "ErrEulaDisappearHomeNixSign__3RplFv", nothing},
    {"erreula", "ErrEulaIsAppearHomeNixSign__3RplFv", zero},
    {"erreula", "ErrEulaGetStateErrorViewer__3RplFv", zero},  // hidden
    {"erreula", "ErrEulaIsDecideSelectButtonError__3RplFv", zero},
    {"erreula", "ErrEulaIsDecideSelectLeftButtonError__3RplFv", zero},
    {"erreula", "ErrEulaIsDecideSelectRightButtonError__3RplFv", zero},
    {"erreula", "ErrEulaIsSelectCursorActive__3RplFv", zero},
    {"erreula", "ErrEulaGetSelectButtonNumError__3RplFv", zero},
    {"erreula", "ErrEulaGetResultCode__3RplFv", zero},
    {"erreula", "ErrEulaGetResultType__3RplFv", zero},

    {"swkbd", "SwkbdCreate__3RplFPUcQ3_2nn5swkbd10RegionTypeUiP8FSClient", one},
    {"swkbd", "SwkbdDestroy__3RplFv", nothing},
    {"swkbd", "SwkbdCalc__3RplFRCQ3_2nn5swkbd14ControllerInfo", SwkbdCalc},
    {"swkbd", "SwkbdCalcSubThreadFont__3RplFv", nothing},
    {"swkbd", "SwkbdCalcSubThreadPredict__3RplFv", nothing},
    {"swkbd", "SwkbdIsNeedCalcSubThreadFont__3RplFv", zero},
    {"swkbd", "SwkbdIsNeedCalcSubThreadPredict__3RplFv", zero},
    {"swkbd", "SwkbdDrawTV__3RplFv", nothing},
    {"swkbd", "SwkbdDrawDRC__3RplFv", nothing},
    {"swkbd", "SwkbdAppearInputForm__3RplFRCQ3_2nn5swkbd9AppearArg", SwkbdAppearInputForm},
    {"swkbd", "SwkbdAppearKeyboard__3RplFRCQ3_2nn5swkbd11KeyboardArg", SwkbdAppearKeyboard},
    {"swkbd", "SwkbdDisappearInputForm__3RplFv", SwkbdDisappear},
    {"swkbd", "SwkbdDisappearKeyboard__3RplFv", SwkbdDisappear},
    {"swkbd", "SwkbdGetStateInputForm__3RplFv", SwkbdGetState},
    {"swkbd", "SwkbdGetStateKeyboard__3RplFv", SwkbdGetState},
    {"swkbd", "SwkbdGetInputFormString__3RplFv", SwkbdGetInputFormString},
    {"swkbd", "SwkbdSetInputFormString__3RplFPCw", SwkbdSetInputFormString},
    {"swkbd", "SwkbdGetDrawStringInfo__3RplFPQ3_2nn5swkbd14DrawStringInfo", nothing},
    {"swkbd", "SwkbdGetKeyboardCondition__3RplFPQ3_2nn5swkbd17KeyboardCondition", nothing},
    {"swkbd", "SwkbdIsDecideOkButton__3RplFPb", SwkbdIsDecideOk},
    {"swkbd", "SwkbdIsDecideCancelButton__3RplFPb", SwkbdIsDecideCancel},
    {"swkbd", "SwkbdIsSelectCursorActive__3RplFv", zero},
    {"swkbd", "SwkbdInactivateSelectCursor__3RplFv", nothing},
    {"swkbd", "SwkbdIsCoveredWithSubWindow__3RplFv", zero},
    {"swkbd", "SwkbdIsKeyboardTarget__3RplFPQ3_2nn5swkbd14IEventReceiver", zero},
    {"swkbd", "SwkbdConfirmUnfixAll__3RplFv", nothing},
    {"swkbd", "SwkbdInitLearnDic__3RplFPv", one},
    {"swkbd", "SwkbdMuteAllSound__3RplFb", nothing},
    {"swkbd", "SwkbdSetControllerRemo__3RplFQ3_2nn5swkbd14ControllerType", nothing},
    {"swkbd", "SwkbdSetCursorPos__3RplFi", nothing},
    {"swkbd", "SwkbdSetEnableOkButton__3RplFb", nothing},
    {"swkbd", "SwkbdSetReceiver__3RplFRCQ3_2nn5swkbd11ReceiverArg", [](rt::Cpu& c) { log_receiver("SetReceiver", c.r[3]); }},
    {"swkbd", "SwkbdSetSelectFrom__3RplFi", nothing},
    {"swkbd", "SwkbdSetUserControllerEventObj__3RplFPQ3_2nn5swkbd19IControllerEventObj", nothing},
    {"swkbd", "SwkbdSetUserSoundObj__3RplFPQ3_2nn5swkbd9ISoundObj", nothing},

    {"sysapp", "SYSLaunchSettings", SYSLaunchSettings},
    {"sysapp", "SYSLaunchAccount", SYSLaunchAccount},
    {"vpadbase", "VPADBASEGetHeadphoneStatus", VPADBASEGetHeadphoneStatus},
};

}  // namespace

void provide_offline() { rt::provide(kOffline); }

}  // namespace windwaker
