// The libraries for what this port doesn't have: the network (nn_ac,
// nsysnet, nlibcurl), the Nintendo Network account (nn_act), SpotPass
// (nn_boss), Miiverse (nn_olv: the game's Tingle Bottles), the Wii Remotes
// (padscore), the system's own applications (sysapp), and the GamePad's
// headphone socket (vpadbase).
//
// Each answers as the console does with no network, no Nintendo Network ID,
// no Wii Remote and nothing in the headphone socket: the game has paths for
// all of these, since a player can be in any of those states. Starting
// something that would need them (a connection, a Miiverse post, the system
// settings) fails the way it would offline, and is logged.
//
// Results are nn::Result values: success is 0 or positive; a failure is the
// level in bits 29-31, the module in bits 20-28 and a description.
#include <cstring>

#include "cafe.hpp"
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

constexpr uint32_t kNoController = static_cast<uint32_t>(-1);  // WPAD_ERROR_NO_CONTROLLER
// int32_t WPADProbe(WPADChan, WPADExtensionType*): nothing on any channel.
void WPADProbe(rt::Cpu& c) {
    if (c.r[4]) rt::poke32(c.r[4], 0xFD);  // WPAD_EXT_DEV_NOT_FOUND
    c.r[3] = kNoController;
}
// int32_t KPADReadEx(KPADChan, KPADStatus*, uint32_t count, KPADError*): no samples.
void KPADReadEx(rt::Cpu& c) {
    if (c.r[6]) rt::poke32(c.r[6], kNoController);
    c.r[3] = 0;
}
// uint32_t KPADGetMplsWorkSize(void): the MotionPlus work area a program gives
// KPADSetMplsWorkarea; with no remotes it's never touched.
void KPADGetMplsWorkSize(rt::Cpu& c) { c.r[3] = 0x5FE0; }
void no_controller(rt::Cpu& c) { c.r[3] = kNoController; }
void WPADGetBatteryLevel(rt::Cpu& c) { c.r[3] = 0; }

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
    {"padscore", "WPADControlMotor", nothing},
    {"padscore", "WPADControlSpeaker", no_controller},
    {"padscore", "WPADCanSendStreamData", zero},
    {"padscore", "WPADSendStreamData", no_controller},
    {"padscore", "WENCGetEncodeData", zero},
    {"padscore", "WPADGetBatteryLevel", WPADGetBatteryLevel},

    {"sysapp", "SYSLaunchSettings", SYSLaunchSettings},
    {"sysapp", "SYSLaunchAccount", SYSLaunchAccount},
    {"vpadbase", "VPADBASEGetHeadphoneStatus", VPADBASEGetHeadphoneStatus},
};

}  // namespace

void provide_offline() { rt::provide(kOffline); }

}  // namespace windwaker
