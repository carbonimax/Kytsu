// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#if defined(KYTY_FEX_GUEST)
#include "kernel/semaphore.h"
#endif
#if defined(KYTY_FEX_GUEST)
#include "kernel/eventFlag.h"
#endif
#include "loader/hleAdapter.h"
#include "kernel/pthread.h"
#include "libs/network.h"
// Registration translation units own these native definitions; pointer signatures need only their names here.
namespace Libs::SystemService { struct SystemServiceStatus; struct SystemServiceEvent; }
namespace Libs::VideoOut { struct VideoOutVblankStatus; }
namespace Libs::SaveData { struct SaveDataMount3; struct SaveDataMountPoint; struct SaveDataPrepareParam; struct SaveDataCommitParam; struct SaveDataTransferringMount; struct SaveDataMountResult; struct SaveDataMemorySet2; struct SaveDataMemorySync; struct SaveDataMemoryGet2; struct SaveDataMemorySetup2; struct SaveDataMemorySetupResult; }
#if defined(KYTY_FEX_GUEST)
#include "libs/guestTm.h"
#endif
#if defined(KYTY_FEX_GUEST)
#include "libs/guestFiber.h"
#endif
namespace Libs::Graphics { struct Shader; struct ShaderRegister; struct SizeAlign; namespace Agc { struct CommandBuffer; struct Label; } namespace AgcDriver { struct Packet; } }
namespace Libs::LibJson2 { struct JsonValue; struct JsonString; }
namespace Libs::Audio::AvPlayer { struct AvPlayerInitData; struct AvPlayerInternal; }
namespace Libs::Font { struct FontGenerateGlyphDetail; struct FontMemory; struct FontHorizontalLayout; struct FontVerticalLayout; struct FontGlyphMetrics; struct FontRenderSurface; struct FontRenderResult; }
namespace Libs::UserService { struct UserServiceGamePresets; }
namespace Libs::LibMouse::Mouse { struct MouseData; }
namespace Libs::Controller { struct PadControllerInformation; struct PadData; struct PadVibrationParam; struct PadLightBarParam; struct PadTriggerEffectParam; struct PadTriggerEffectStateInformation; }
namespace Libs::Ime { struct KeyboardParam; struct Event; }
namespace Libs::LibNpUniversalDataSystem { struct NpUniversalDataSystemInitParam; struct NpUniversalDataSystemEvent; struct NpUniversalDataSystemEventPropertyObject; struct NpUniversalDataSystemEventPropertyArray; }
namespace Libs::LibContentExport::ContentExport { struct ContentExportInitParam2; }
namespace Libs::PlayGo { struct PlayGoInitParams; }
namespace Libs::Audio::AudioOut2 { struct AudioOut2ContextParam; struct AudioOut2PortParam; struct AudioOut2PortState; struct AudioOut2SpeakerInfo; struct AudioOut2Attribute; }
namespace Libs::LibAudioPropagation { struct AudioPropagationSystemMemory; }
namespace Libs::LibKernel::FileSystem { struct FileStat; }
namespace Libs::LibKernel::EventQueue { struct KernelEvent; }
namespace Libs::LibNpEntitlementAccess { struct NpEntitlementAccessInitParam; struct NpEntitlementAccessBootParam; struct NpEntitlementAccessAddcontEntitlementInfo; }
namespace Loader { struct EntryParams; }
#if defined(KYTY_FEX_GUEST)
namespace Libs::SystemService { struct SystemServiceDisplaySafeAreaInfo; }
namespace Libs::Ime { struct KeyboardInfo; struct KeyboardResourceIdArray; }
namespace Libs::Dialog::ImeDialog { struct Result; }
namespace Libs::LibGameUpdate { struct GameUpdateAddcontVersionInfo; struct GameUpdateCheckParam; struct GameUpdateCheckResult; }
namespace Libs::LibHttp { struct SceHttpUriElement; }
namespace Libs::LibJson2 { struct JsonInitParameter2; }
namespace Libs::LibNpAuth { struct NpAuthGetAuthorizationCodeParameterV3; struct NpAuthGetIdTokenParameterV3; }
namespace Libs::LibNpEntitlementAccess { struct NpEntitlementAccessEntitlementKey; struct NpEntitlementAccessRequestEntitlementInfoListParam; struct NpEntitlementAccessServiceEntitlementInfo; struct NpEntitlementAccessTransactionId; struct NpEntitlementAccessUnifiedEntitlementInfo; struct NpServiceEntitlementLabel; struct NpUnifiedEntitlementLabel; }
namespace Libs::LibNpGameIntent { struct NpGameIntentData; struct NpGameIntentInfo; }
namespace Libs::LibNpTrophy2 { struct NpTrophy2Data; struct NpTrophy2Details; struct NpTrophy2GameData; struct NpTrophy2GameDetails; struct NpTrophy2GroupData; struct NpTrophy2GroupDetails; }
namespace Libs::LibNpWebApi2 { struct NpWebApi2ResponseInformationOption; }
namespace Libs::LibNpUniversalDataSystem { struct NpUniversalDataSystemMemoryStat; }
namespace Libs::Network::NetCtl { struct NetCtlNatInfo; }
namespace Libs::Network::NpManager { struct NpCheckPremiumParameter; struct NpCheckPremiumResult; }
namespace Libs::LibRtc::Rtc { struct RtcTick; }
#endif
namespace Loader {
// Frozen audited types, plus the paired cxa_atexit/cxa_finalize contract. A type change requires a contract review.
struct HleExpected { std::string_view name; HleType result; std::array<HleType,12> arguments; size_t count; };
template<typename R,typename... A> constexpr HleExpected HleAudited(std::string_view name) { static_assert(sizeof...(A)<=std::tuple_size_v<decltype(HleExpected::arguments)>); return {name,HleTypeFor<R>(),{HleTypeFor<A>()...},sizeof...(A)}; }
static_assert(sizeof(Libs::LibKernel::KernelTimespec)==16 && sizeof(size_t)==8 && sizeof(bool)==1 && alignof(bool)==1 && sizeof(uint32_t)==4 && alignof(uint32_t)==4,"guest fixed-size scalar outputs require the audited ABI");
inline constexpr HleExpected hle_expected[] = {
 HleAudited<int,void**,size_t,int,int,const char*>("Memory::KernelMapNamedFlexibleMemory"),
 HleAudited<int,const Libs::Graphics::AgcDriver::Packet*>("Gen5Driver::AgcDriverSubmitDcb"),
 HleAudited<int,uint32_t,const Libs::Graphics::AgcDriver::Packet*>("Gen5Driver::AgcDriverSubmitAcb"),
 HleAudited<int,int32_t,uint32_t*>("ConvertKeycode::ConvertKeycodeGetImeKeyboardType"),
 HleAudited<int,int,int,int,const void*>("Controller::PadOpen"),
 HleAudited<int,int,bool>("PadSetTiltCorrectionState"),
 HleAudited<int,int,Libs::Controller::PadTriggerEffectStateInformation*>("Controller::PadGetTriggerEffectState"),
 HleAudited<int,int,Libs::Controller::PadControllerInformation*>("Controller::PadGetControllerInformation"),
 HleAudited<int,int,Libs::Controller::PadData*,int>("Controller::PadRead"),
 HleAudited<int,int32_t,Libs::LibMouse::Mouse::MouseData*,int32_t>("Mouse::MouseRead"),
 HleAudited<int,int,const Libs::Controller::PadTriggerEffectParam*>("Controller::PadSetTriggerEffect"),
 HleAudited<int,int,const Libs::Controller::PadVibrationParam*>("Controller::PadSetVibration"),
 HleAudited<int,int,const Libs::Controller::PadLightBarParam*>("Controller::PadSetLightBar"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint8_t,uint16_t,uint8_t,uint8_t,const volatile Libs::Graphics::Agc::Label*,uint8_t,uint64_t,uint16_t,uint16_t,uint8_t,uint32_t>("Gen5::AgcCbReleaseMem"),
 HleAudited<void*,uint32_t>("Gen5::AgcGetRegisterDefaults2"),
 HleAudited<int,uint32_t*,uint32_t>("Gen5::AgcInit"),
 HleAudited<void*,uint32_t>("Gen5::AgcGetRegisterDefaults2Internal"),
 HleAudited<void,uint8_t*>("Gen5::AgcGetIsTrinityMode"),
 HleAudited<int,uint32_t**,uint32_t*,int>("Gen5::AgcGetDataPacketPayloadAddress"),
 HleAudited<int,uint32_t*,uint64_t>("Gen5::AgcWriteDataPatchSetAddressOrOffset"),
 HleAudited<int,uint32_t*,const volatile Libs::Graphics::Agc::Label*>("Gen5::AgcQueueEndOfPipeActionPatchAddress"),
 HleAudited<int,uint32_t*,const volatile void*>("Gen5::AgcWaitRegMemPatchAddress"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint32_t,const uint32_t*,uint32_t>("Gen5::AgcCbSetShRegisterRangeDirect"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,const volatile Libs::Graphics::ShaderRegister*,uint32_t>("Gen5::AgcCbSetShRegistersDirect"),
#if defined(KYTY_FEX_GUEST)
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,const volatile Libs::Graphics::ShaderRegister*,uint32_t>("Gen5::AgcCbSetUcRegistersDirect"),
#endif
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,const char*,uint32_t>("Gen5::AgcDcbPushMarker"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,const char*,uint32_t>("Gen5::AgcAcbPushMarker"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint8_t,uint8_t,uint8_t,uint8_t,const volatile void*,uint64_t,uint64_t,uint32_t>("Gen5::AgcDcbWaitRegMem"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint8_t,uint8_t,uint8_t,const volatile void*,uint64_t,uint64_t,uint32_t>("Gen5::AgcAcbWaitRegMem"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint8_t,uint8_t,uint64_t,uint8_t,uint8_t,uint64_t,uint32_t,uint8_t,uint8_t>("Gen5::AgcAcbDmaData"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint8_t,uint8_t,uint8_t,uint64_t,uint8_t,uint8_t,uint64_t,uint32_t,uint8_t,uint8_t,uint8_t>("Gen5::AgcDcbDmaData"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint8_t,uint32_t,uint32_t,const volatile void*,uint64_t,uint32_t>("Gen5::AgcDcbAcquireMem"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint32_t,const volatile void*,uint64_t,uint32_t>("Gen5::AgcAcbAcquireMem"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint32_t>("Gen5::AgcDcbContextStateOp"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint8_t,const volatile void*>("Gen5::AgcDcbEventWrite"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint32_t>("Gen5::AgcCbNop"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint8_t,uint8_t,uint64_t,const void*,uint32_t,uint8_t,uint8_t>("Gen5::AgcDcbWriteData"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint32_t,uint64_t>("Gen5::AgcDcbDrawIndexAuto"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint32_t,uint32_t,uint64_t>("Gen5::AgcDcbDrawIndexOffset"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint32_t,uint64_t>("Gen5::AgcDcbDrawIndexIndirect"),
#if defined(KYTY_FEX_GUEST)
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint32_t,uint64_t>("Gen5::AgcDcbDrawIndirect"),
#endif
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint32_t,int32_t>("Gen5::AgcDcbWaitUntilSafeForRendering"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint8_t,const volatile void*,uint32_t,uint32_t,uint8_t,uint8_t,uint32_t>("Gen5::AgcDcbGetLodStats"),
 HleAudited<int,Libs::Graphics::ShaderRegister*,Libs::Graphics::ShaderRegister*,const Libs::Graphics::Shader*,const Libs::Graphics::Shader*,uint32_t>("Gen5::AgcCreatePrimState"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint8_t,const volatile void*>("Gen5::AgcAcbEventWrite"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint32_t,uint32_t,uint32_t,uint32_t>("Gen5::AgcCbDispatch"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint64_t>("Gen5::AgcDcbSetIndexBuffer"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint32_t,const volatile void*>("Gen5::AgcDcbSetBaseIndirectArgs"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*>("Gen5::AgcDcbStallCommandBufferParser"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint32_t>("Gen5::AgcDcbSetIndexCount"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint32_t,uint32_t>("Gen5::AgcDcbDispatchIndirect"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,const volatile void*,uint32_t>("Gen5::AgcAcbDispatchIndirect"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint32_t,uint32_t,uint32_t>("Gen5::AgcDcbSetIndexSize_0600"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint32_t>("Gen5::AgcDcbSetNumInstances"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint32_t,int32_t,uint32_t,int64_t>("Gen5::AgcDcbSetFlip"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*>("Gen5::AgcDcbPopMarker"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*>("Gen5::AgcAcbPopMarker"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint32_t>("Gen5::AgcAcbResetQueue"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,uint32_t,uint32_t>("Gen5::AgcDcbResetQueue"),
 HleAudited<int,uint32_t*,const volatile Libs::Graphics::ShaderRegister*>("Gen5::AgcSetCxRegIndirectPatchSetAddress"),
 HleAudited<int,uint32_t*,const volatile Libs::Graphics::ShaderRegister*>("Gen5::AgcSetUcRegIndirectPatchSetAddress"),
 HleAudited<int,uint32_t*,const volatile Libs::Graphics::ShaderRegister*>("Gen5::AgcSetShRegIndirectPatchSetAddress"),
 HleAudited<int,uint32_t*,uint32_t>("Gen5::AgcSetCxRegIndirectPatchAddRegisters"),
 HleAudited<int,uint32_t*,uint32_t>("Gen5::AgcSetUcRegIndirectPatchAddRegisters"),
 HleAudited<int,uint32_t*,uint32_t>("Gen5::AgcSetShRegIndirectPatchAddRegisters"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,const volatile Libs::Graphics::ShaderRegister*,uint32_t>("Gen5::AgcDcbSetCxRegistersIndirect"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,const volatile Libs::Graphics::ShaderRegister*,uint32_t>("Gen5::AgcDcbSetShRegistersIndirect"),
 HleAudited<uint32_t*,Libs::Graphics::Agc::CommandBuffer*,const volatile Libs::Graphics::ShaderRegister*,uint32_t>("Gen5::AgcDcbSetUcRegistersIndirect"),
#if defined(KYTY_FEX_GUEST)
 HleAudited<int,Libs::LibKernel::Semaphore::KernelSema*,const char*,uint32_t,int,int,void*>("Semaphore::KernelCreateSema"),
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<int,Libs::LibKernel::Semaphore::KernelSema,int,Libs::LibKernel::KernelUseconds*>("Semaphore::KernelWaitSema"),
 HleAudited<int,Libs::LibKernel::Semaphore::KernelSema,int>("Semaphore::KernelSignalSema"),
 HleAudited<int,Libs::LibKernel::Semaphore::KernelSema,int>("Semaphore::KernelPollSema"),
 HleAudited<int,Libs::LibKernel::Semaphore::KernelSema,int,int*>("Semaphore::KernelCancelSema"),
 HleAudited<int,Libs::LibKernel::Semaphore::KernelSema>("Semaphore::KernelDeleteSema"),
 HleAudited<int,Libs::LibKernel::EventFlag::KernelEventFlag*,const char*,uint32_t,uint64_t,const void*>("EventFlag::KernelCreateEventFlag"),
 HleAudited<int,Libs::LibKernel::EventFlag::KernelEventFlag,uint64_t,uint32_t,uint64_t*,Libs::LibKernel::KernelUseconds*>("EventFlag::KernelWaitEventFlag"),
 HleAudited<int,Libs::LibKernel::EventFlag::KernelEventFlag,uint64_t>("EventFlag::KernelSetEventFlag"),
 HleAudited<int,Libs::LibKernel::EventFlag::KernelEventFlag,uint64_t>("EventFlag::KernelClearEventFlag"),
 HleAudited<int,Libs::LibKernel::EventFlag::KernelEventFlag,uint64_t,int*>("EventFlag::KernelCancelEventFlag"),
 HleAudited<int,Libs::LibKernel::EventFlag::KernelEventFlag>("EventFlag::KernelDeleteEventFlag"),
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<int32_t,const void*,Libs::LibAudioPropagation::AudioPropagationSystemMemory*>("LibAudioPropagation::AudioPropagationSystemQueryMemory"),
 HleAudited<int32_t,const void*,Libs::LibAudioPropagation::AudioPropagationSystemMemory*,uint64_t*>("LibAudioPropagation::AudioPropagationSystemCreate"),
 HleAudited<int32_t,uint64_t,uint64_t*>("LibAudioPropagation::AudioPropagationRoomCreate"),
 HleAudited<int32_t,uint64_t,const void*,uint64_t*>("LibAudioPropagation::AudioPropagationSystemRegisterMaterial"),
 HleAudited<int32_t,uint64_t,const void*,uint32_t>("LibAudioPropagation::AudioPropagationSystemSetAttributes"),
 HleAudited<int32_t,uint64_t,void*,uint32_t*>("LibAudioPropagation::AudioPropagationSystemGetRays"),
#endif
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_GUEST)
 HleAudited<Libs::Audio::AvPlayer::AvPlayerInternal*,Libs::Audio::AvPlayer::AvPlayerInitData*>("AvPlayer::AvPlayerInit"),
 HleAudited<int,const void*,Libs::Audio::AvPlayer::AvPlayerInternal**>("AvPlayer::AvPlayerInitEx"),
 HleAudited<int,Libs::Audio::AvPlayer::AvPlayerInternal*,const void*>("AvPlayer::AvPlayerPostInit"),
 HleAudited<int,Libs::Audio::AvPlayer::AvPlayerInternal*>("AvPlayer::AvPlayerClose"),
 HleAudited<int,void*,void*>("AvPlayer::AvPlayerSetLogCallback"),
 HleAudited<int,Libs::Audio::AvPlayer::AvPlayerInternal*,uint64_t>("AvPlayer::AvPlayerJumpToTime"),
 HleAudited<int,Libs::Audio::AvPlayer::AvPlayerInternal*,const char*>("AvPlayer::AvPlayerAddSource"),
 HleAudited<int,Libs::Audio::AvPlayer::AvPlayerInternal*,uint32_t,const void*>("AvPlayer::AvPlayerAddSourceEx"),
 HleAudited<int,Libs::Audio::AvPlayer::AvPlayerInternal*>("AvPlayer::AvPlayerStreamCount"),
 HleAudited<int,Libs::Audio::AvPlayer::AvPlayerInternal*,uint32_t,void*>("AvPlayer::AvPlayerGetStreamInfo"),
 HleAudited<int,Libs::Audio::AvPlayer::AvPlayerInternal*,uint32_t,void*>("AvPlayer::AvPlayerGetStreamInfoEx"),
 HleAudited<int,Libs::Audio::AvPlayer::AvPlayerInternal*,uint32_t>("AvPlayer::AvPlayerEnableStream"),
#endif
 HleAudited<const Libs::LibJson2::JsonValue*,const Libs::LibJson2::JsonValue*,const char*>("LibJson2::JsonValueIndexString"),
 HleAudited<const Libs::LibJson2::JsonValue*,const Libs::LibJson2::JsonValue*,uint64_t>("LibJson2::JsonValueIndexUInt"),
 HleAudited<Libs::LibJson2::JsonValue*,Libs::LibJson2::JsonValue*,const Libs::LibJson2::JsonString*>("LibJson2::JsonValueReferValueKey"),
 HleAudited<Libs::LibJson2::JsonValue*,Libs::LibJson2::JsonValue*,const Libs::LibJson2::JsonValue*>("LibJson2::JsonValueAssign"),
 HleAudited<uint32_t,const Libs::LibJson2::JsonValue*>("LibJson2::JsonValueGetType"),
 HleAudited<int32_t,const Libs::LibJson2::JsonValue*>("LibJson2::JsonValueCount"),
 HleAudited<Libs::LibJson2::JsonString*,Libs::LibJson2::JsonString*>("LibJson2::JsonStringCtor"),
 HleAudited<void,const Libs::LibJson2::JsonValue*,Libs::LibJson2::JsonString*>("LibJson2::JsonValueToString"),
 HleAudited<const char*,const Libs::LibJson2::JsonString*>("LibJson2::JsonStringCStr"),
 HleAudited<const double*,const Libs::LibJson2::JsonValue*>("LibJson2::JsonValueGetReal"),
 HleAudited<const bool*,const Libs::LibJson2::JsonValue*>("LibJson2::JsonValueGetBoolean"),
 HleAudited<const int64_t*,const Libs::LibJson2::JsonValue*>("LibJson2::JsonValueGetInteger"),
 HleAudited<int,void*,Libs::Font::FontVerticalLayout*>("Font::FontGetVerticalLayout"),
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<int>("CommonDialog::CommonDialogInitialize"),
 HleAudited<int>("Gen5::AgcSuspendPoint"),
 HleAudited<int>("Gen5::AgcDriverRegisterOwner"),
 HleAudited<int>("Controller::PadInit"),
 HleAudited<int>("Mouse::MouseInit"),
 HleAudited<int,int,int32_t,int32_t,const void*>("Mouse::MouseOpen"),
 HleAudited<int,size_t,int,uint64_t>("LibShare::ShareInitialize"),
 HleAudited<int,void*,void*>("Share::ShareRegisterContentEventCallback"),
 HleAudited<int>("NetCtl::NetCtlInit"),
 HleAudited<int,void*,int>("Rudp::RudpInit"),
 HleAudited<int,void (*)(int,int,int,void*),void*>("Rudp::RudpSetEventHandler"),
 HleAudited<int,uint32_t,uint32_t>("Rudp::RudpEnableInternalIOThread"),
 HleAudited<void*,void*>("LibJson2::JsonMemAllocatorCtor"),
 HleAudited<void*,void*>("LibJson2::JsonInitializerCtor"),
 HleAudited<int,void*,const void*>("LibJson2::JsonInitializerInitializeV1"),
 HleAudited<int32_t,void*,void*,void*>("LibJson2::JsonInitializerSetGlobalNullAccessCallback"),
 HleAudited<void*,void*>("LibJson2::JsonValueCtor"),
 HleAudited<void,Libs::LibJson2::JsonValue*,bool>("LibJson2::JsonValueSetBool"),
 HleAudited<void,Libs::LibJson2::JsonValue*,int64_t>("LibJson2::JsonValueSetInt"),
 HleAudited<void,Libs::LibJson2::JsonValue*,uint64_t>("LibJson2::JsonValueSetUInt"),
 HleAudited<void,Libs::LibJson2::JsonValue*,double>("LibJson2::JsonValueSetDouble"),
 HleAudited<void,Libs::LibJson2::JsonValue*,const Libs::LibJson2::JsonString*>("LibJson2::JsonValueSetString"),
 HleAudited<void,Libs::LibJson2::JsonValue*,uint32_t>("LibJson2::JsonValueSetType"),
 HleAudited<void,void*>("LibJson2::JsonValueDtor"),
 HleAudited<int32_t,Libs::LibJson2::JsonValue*,const char*,size_t>("LibJson2::JsonParserParse"),
 HleAudited<Libs::LibJson2::JsonString*,Libs::LibJson2::JsonString*,const char*>("LibJson2::JsonStringCStringCtor"),
 HleAudited<void,Libs::LibJson2::JsonString*>("LibJson2::JsonStringDtor"),
 HleAudited<int,const char*,int,int>("LibNet::NetPoolCreate"),
 HleAudited<int,uint64_t>("Ssl::SslInit"),
 HleAudited<int,int,int,uint64_t>("Http::HttpInit"),
 HleAudited<int,int,const char*,int,int>("Http::HttpCreateTemplate"),
 HleAudited<int,int,const char*,int>("Http::HttpCreateConnectionWithURL"),
 HleAudited<int,int,Libs::Network::Http::HttpEpollHandle*>("Http::HttpCreateEpoll"),
 HleAudited<int,int,Libs::Network::Http::HttpsCallback,void*>("Http::HttpsSetSslCallback"),
 HleAudited<int,int,int,size_t,int>("LibHttp2::Http2Init"),
 HleAudited<int,int,size_t>("LibNpWebApi2::NpWebApi2Initialize"),
 HleAudited<int,int,int>("LibNpWebApi2::NpWebApi2CreateUserContext"),
 HleAudited<int,int>("LibNpWebApi2::NpWebApi2PushEventCreateHandle"),
 HleAudited<int,const void*>("LibNpGameIntent::NpGameIntentInitialize"),
 HleAudited<int,int*,int,uint32_t,uint64_t>("LibNpTrophy2::NpTrophy2CreateContext"),
 HleAudited<int,int*>("LibNpTrophy2::NpTrophy2CreateHandle"),
 HleAudited<int,int,int,uint64_t>("LibNpTrophy2::NpTrophy2RegisterContext"),
 HleAudited<int,int>("LibNpTrophy2::NpTrophy2DestroyHandle"),
 HleAudited<int,Libs::Font::FontMemory*,void*,uint32_t,const void*,void*,void (*)(void*,void*,void*),void*>("Font::FontMemoryInit"),
 HleAudited<void*,int>("FontFt::FontSelectLibraryFt"),
 HleAudited<void*,int>("FontFt::FontSelectRendererFt"),
 HleAudited<int,const Libs::Font::FontMemory*,void*,uint64_t,void**>("Font::FontCreateLibraryWithEdition"),
 HleAudited<int,const Libs::Font::FontMemory*,void*,uint64_t,void**>("Font::FontCreateRendererWithEdition"),
 HleAudited<int,void*,uint32_t,uint32_t,const void*,void**>("Font::FontOpenFontSet"),
 HleAudited<int,void*,const void*,uint32_t,const void*,void**>("Font::FontOpenFontMemory"),
 HleAudited<int,void*,void*,void**>("Font::FontOpenFontInstance"),
 HleAudited<int,void*,void*>("Font::FontBindRenderer"),
 HleAudited<int,void*>("Font::FontUnbindRenderer"),
 HleAudited<int,void*>("Font::FontCloseFont"),
 HleAudited<int,void**>("Font::FontDestroyRenderer"),
 HleAudited<int,void*,float,float>("Font::FontSetScalePixel"),
 HleAudited<int,void*,float,float>("Font::FontSetupRenderScalePixel"),
 HleAudited<int,void*,float>("Font::FontSetupRenderEffectSlant"),
 HleAudited<int,void*,float>("Font::FontSetEffectSlant"),
 HleAudited<int,void*,float,float,uint32_t>("Font::FontSetEffectWeight"),
 HleAudited<int,void*,float,float,uint32_t>("Font::FontSetupRenderEffectWeight"),
 HleAudited<int,void*,Libs::Font::FontHorizontalLayout*>("Font::FontGetHorizontalLayout"),
 HleAudited<int,void*,uint32_t,Libs::Font::FontGlyphMetrics*>("Font::FontGetRenderCharGlyphMetrics"),
 HleAudited<void,Libs::Font::FontRenderSurface*,void*,int,int,int,int>("Font::FontRenderSurfaceInit"),
 HleAudited<int,void*,uint32_t,const Libs::Font::FontGenerateGlyphDetail*,void**>("Font::FontGenerateCharGlyph"),
 HleAudited<int,void*,int,int*>("Font::FontGlyphDefineAttribute"),
 HleAudited<int,const Libs::Font::FontMemory*,void**>("Font::FontDeleteGlyph"),
 HleAudited<int,void*,uint32_t,Libs::Font::FontRenderSurface*,float,float,Libs::Font::FontGlyphMetrics*,Libs::Font::FontRenderResult*>("Font::FontRenderCharGlyphImageHorizontal"),
 HleAudited<int,void*>("Font::FontSupportSystemFonts"),
 HleAudited<int,void*,uint32_t,uint32_t>("Font::FontSupportExternalFonts"),
 HleAudited<int,void*,void*,uint32_t>("Font::FontAttachDeviceCacheBuffer"),
 HleAudited<int,int32_t,const Libs::Ime::KeyboardParam*>("ImeKeyboardOpen"),
 HleAudited<int,int32_t>("ImeKeyboardClose"),
 HleAudited<int,void(KYTY_SYSV_ABI*)(void*,const Libs::Ime::Event*)>("ImeUpdate"),
 HleAudited<int,const Libs::LibNpUniversalDataSystem::NpUniversalDataSystemInitParam*>("LibNpUniversalDataSystem::NpUniversalDataSystemInitialize"),
 HleAudited<int,const Libs::LibContentExport::ContentExport::ContentExportInitParam2*>("ContentExport::ContentExportInit2"),
 HleAudited<int,const Libs::PlayGo::PlayGoInitParams*>("PlayGo::PlayGoInitialize"),
 HleAudited<int,int*,const void*>("PlayGo::PlayGoOpen"),
 HleAudited<int>("PlayGo::PlayGoTerminate"),
 HleAudited<int>("AudioOut2::AudioOut2Initialize"),
 HleAudited<int,Libs::Audio::AudioOut2::AudioOut2ContextParam*>("AudioOut2::AudioOut2ContextResetParam"),
 HleAudited<int,const Libs::Audio::AudioOut2::AudioOut2ContextParam*,size_t*>("AudioOut2::AudioOut2ContextQueryMemory"),
 HleAudited<int,const Libs::Audio::AudioOut2::AudioOut2ContextParam*,void*,size_t,uint64_t*>("AudioOut2::AudioOut2ContextCreate"),
 HleAudited<int,uint32_t,uintptr_t*>("AudioOut2::AudioOut2UserCreate"),
 HleAudited<int,uint64_t,const Libs::Audio::AudioOut2::AudioOut2PortParam*,uint64_t*>("AudioOut2::AudioOut2PortCreate"),
 HleAudited<int,uint64_t>("AudioOut2::AudioOut2PortDestroy"),
 HleAudited<int,uint64_t,Libs::Audio::AudioOut2::AudioOut2PortState*>("AudioOut2::AudioOut2PortGetState"),
 HleAudited<int,Libs::Audio::AudioOut2::AudioOut2SpeakerInfo*,uint32_t>("AudioOut2::AudioOut2GetSpeakerInfo"),
 HleAudited<int,uint64_t,const Libs::Audio::AudioOut2::AudioOut2Attribute*,uint32_t>("AudioOut2::AudioOut2PortSetAttributes"),
 HleAudited<int,uint64_t>("AudioOut2::AudioOut2ContextAdvance"),
 HleAudited<int,uint64_t,uint32_t>("AudioOut2::AudioOut2ContextPush"),
 HleAudited<int,uint64_t,uint32_t*,uint32_t*>("AudioOut2::AudioOut2ContextGetQueueLevel"),
 HleAudited<int,int*,int,uint32_t,uint64_t>("LibNpUniversalDataSystem::NpUniversalDataSystemCreateContext"),
 HleAudited<int,int*>("LibNpUniversalDataSystem::NpUniversalDataSystemCreateHandle"),
 HleAudited<int,int,int,uint64_t>("LibNpUniversalDataSystem::NpUniversalDataSystemRegisterContext"),
 HleAudited<int,int>("LibNpUniversalDataSystem::NpUniversalDataSystemDestroyHandle"),
 HleAudited<int,bool*>("SystemService::SystemServiceGetNoticeScreenSkipFlag"),
 HleAudited<int,uint32_t*>("Acm::AcmContextCreate"),
 HleAudited<int,const Libs::LibNpEntitlementAccess::NpEntitlementAccessInitParam*,Libs::LibNpEntitlementAccess::NpEntitlementAccessBootParam*>("LibNpEntitlementAccess::NpEntitlementAccessInitialize"),
 HleAudited<int,uint32_t,Libs::LibNpEntitlementAccess::NpEntitlementAccessAddcontEntitlementInfo*,uint32_t,uint32_t*>("LibNpEntitlementAccess::NpEntitlementAccessGetAddcontEntitlementInfoList"),
 HleAudited<int,int,int,int,const void*>("VideoOut::VideoOutOpen"),
 HleAudited<int,int>("VideoOut::VideoOutIsFlipPending"),
 HleAudited<int,int,Libs::VideoOut::VideoOutVblankStatus*>("VideoOut::VideoOutGetVblankStatus"),
 HleAudited<int,void*,void*,void*>("Ampr::AprCommandBufferConstructor"),
 HleAudited<int,void*,void*,uint32_t>("Ampr::CommandBufferSetBuffer"),
 HleAudited<int,void*,uint64_t,uint64_t,uint32_t,void*,uint64_t,uint64_t>("Ampr::AprCommandBufferReadFile"),
 HleAudited<uint32_t,void*>("Ampr::CommandBufferGetNumCommands"),
 HleAudited<uint64_t,void*>("Ampr::CommandBufferGetCurrentOffset"),
 HleAudited<int,void*>("Ampr::CommandBufferReset"),
 HleAudited<int,int64_t,int,void*>("Gen5Driver::AgcDriverAddEqEvent"),
 HleAudited<int,Libs::Graphics::Shader**,void*,const volatile void*>("Gen5::AgcCreateShader"),
 HleAudited<int,Libs::Graphics::SizeAlign*,const Libs::Graphics::Shader*,const Libs::Graphics::Shader*>("Gen5::AgcGetFusedShaderSize"),
 HleAudited<int,Libs::Graphics::Shader*,const Libs::Graphics::Shader*,const Libs::Graphics::Shader*,void*>("Gen5::AgcFuseShaderHalves_0200"),
 HleAudited<int,Libs::Graphics::ShaderRegister*,const Libs::Graphics::Shader*,const Libs::Graphics::Shader*>("Gen5::AgcCreateInterpolantMapping"),
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<int,const char* const*,uint32_t,uint32_t*,uint64_t*,uint32_t*>("Apr::ResolveFilepathsToIdsAndFileSizes"),
 HleAudited<int,const char*,Libs::LibKernel::FileSystem::FileStat*>("FileSystem::KernelStat"),
 HleAudited<int,const char*,int,uint16_t>("FileSystem::KernelOpen"),
 HleAudited<int,const char*>("FileSystem::KernelUnlink"),
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_GUEST)
 HleAudited<int64_t,int,void*,size_t,int64_t>("FileSystem::KernelPread"),
#endif
 HleAudited<int,int,Libs::LibKernel::FileSystem::FileStat*>("FileSystem::KernelFstat"),
 HleAudited<int,int,char*,int>("FileSystem::KernelGetdents"),
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<int,int>("FileSystem::KernelClose"),
#endif
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<int,void*,uint32_t,void*,uint32_t*>("Apr::SubmitCommandBufferAndGetResult"),
 HleAudited<int,uint32_t>("Apr::WaitCommandBuffer"),
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<int32_t,Libs::Fiber::FiberObject*,const char*,Libs::Fiber::GuestFiberEntry,uint64_t,void*,uint64_t,const Libs::Fiber::FiberOptParam*,uint32_t>("Fiber::FiberInitialize"),
 HleAudited<int32_t,Libs::Fiber::FiberObject*>("Fiber::FiberFinalize"),
 HleAudited<int32_t,Libs::Fiber::FiberObject*,uint64_t,uint64_t*>("Fiber::FiberRun"),
 HleAudited<int32_t,uint64_t,uint64_t*>("Fiber::FiberReturnToThread"),
 HleAudited<int32_t,Libs::Fiber::FiberObject*,uint64_t,uint64_t*>("Fiber::FiberSwitch"),
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<uint64_t>("LibKernel::KernelGetProcessTime"),
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<int,const void*,uint64_t,const char*>("Memory::KernelSetVirtualRangeName"),
#if defined(KYTY_FEX_GUEST)
 HleAudited<int,const void*,uint64_t>("Memory::KernelClearVirtualRangeName"),
#endif
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<int,const void*,size_t,int>("Memory::KernelMprotect"),
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<int64_t,int,const void*,size_t>("LibKernel::write"),
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<Libs::LibC::GuestTm*,const int64_t*>("LibC::libc_localtime"),
 HleAudited<Libs::LibC::GuestTm*,const int64_t*>("LibC::libc_gmtime"),
 HleAudited<int64_t,Libs::LibC::GuestTm*>("LibC::libc_mktime"),
 HleAudited<size_t,char*,size_t,const char*,const Libs::LibC::GuestTm*>("LibC::libc_strftime"),
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<int64_t,int64_t*>("LibC::libc_time"),
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<int>("NpManager::NpCheckCallback"),
 HleAudited<int,int,uint64_t*>("NpManager::NpGetAccountIdA"),
 HleAudited<int,const char*,const Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject*,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEvent**,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject**>("LibNpUniversalDataSystem::NpUniversalDataSystemCreateEvent"),
 HleAudited<int,int,int,const void*,uint64_t>("LibNpUniversalDataSystem::NpUniversalDataSystemPostEvent"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArray*,const char*>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArraySetString"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject*,const char*,const char*>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObjectSetString"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject*,const char*,const Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArray*,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArray**>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObjectSetArray"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEvent*>("LibNpUniversalDataSystem::NpUniversalDataSystemDestroyEvent"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject**>("LibNpUniversalDataSystem::NpUniversalDataSystemCreateEventPropertyObject"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArray**>("LibNpUniversalDataSystem::NpUniversalDataSystemCreateEventPropertyArray"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject*,const char*,const Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject*,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject**>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObjectSetObject"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArray*,const Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject*,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject**>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArraySetObject"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArray*,const Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArray*,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArray**>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArraySetArray"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject*>("LibNpUniversalDataSystem::NpUniversalDataSystemDestroyEventPropertyObject"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArray*>("LibNpUniversalDataSystem::NpUniversalDataSystemDestroyEventPropertyArray"),
 HleAudited<int,int,int*>("SystemService::SystemServiceParamGetInt"),
 HleAudited<int>("SystemService::SystemServiceHideSplashScreen"),
 HleAudited<int,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t>("UserService::UserServicePlatformPrivacyWs1Stub"),
 HleAudited<int,int,Libs::UserService::UserServiceGamePresets*>("UserService::UserServiceGetGamePresets"),
 HleAudited<int,int,int32_t*>("UserService::UserServiceGetAccessibilityVibration"),
 HleAudited<int,int,int32_t*>("UserService::UserServiceGetAccessibilityTriggerEffect"),
 HleAudited<int,Libs::SystemService::SystemServiceStatus*>("SystemService::SystemServiceGetStatus"),
 HleAudited<int,Libs::SystemService::SystemServiceEvent*>("SystemService::SystemServiceReceiveEvent"),
 HleAudited<int,const void*>("UserService::UserServiceInitialize"),
 HleAudited<int,const void*>("::Libs::SaveData::SaveDataInitialize3"),
 HleAudited<int,uint32_t>("::Libs::SaveData::SaveDataCreateTransactionResource"),
 HleAudited<int,int32_t>("::Libs::SaveData::SaveDataDeleteTransactionResource"),
 HleAudited<int,const struct Libs::SaveData::SaveDataMount3*,Libs::SaveData::SaveDataMountResult*>("::Libs::SaveData::SaveDataMount3"),
 HleAudited<int,const Libs::SaveData::SaveDataMountPoint*,uint32_t,const void*,size_t>("::Libs::SaveData::SaveDataSetParam"),
 HleAudited<int,uint32_t,const Libs::SaveData::SaveDataMountPoint*>("::Libs::SaveData::SaveDataUmount2"),
 HleAudited<int,const Libs::SaveData::SaveDataMountPoint*,const Libs::SaveData::SaveDataPrepareParam*>("::Libs::SaveData::SaveDataPrepare"),
 HleAudited<int,const Libs::SaveData::SaveDataCommitParam*>("::Libs::SaveData::SaveDataCommit"),
 HleAudited<int,const Libs::SaveData::SaveDataTransferringMount*,Libs::SaveData::SaveDataMountResult*>("::Libs::SaveData::SaveDataTransferringMount"),
 HleAudited<int,const Libs::SaveData::SaveDataMemorySync*>("::Libs::SaveData::SaveDataSyncSaveDataMemory"),
 HleAudited<int,const Libs::SaveData::SaveDataMemorySet2*>("::Libs::SaveData::SaveDataSetSaveDataMemory2"),
 HleAudited<int,Libs::SaveData::SaveDataMemoryGet2*>("::Libs::SaveData::SaveDataGetSaveDataMemory2"),
 HleAudited<int,const Libs::SaveData::SaveDataMemorySetup2*,Libs::SaveData::SaveDataMemorySetupResult*>("::Libs::SaveData::SaveDataSetupSaveDataMemory2"),
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<int,const char*>("LibC::puts"),
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<uint64_t>("LibKernel::KernelGetProcessTimeCounter"),
 HleAudited<uint64_t>("LibKernel::KernelGetProcessTimeCounterFrequency"),
 HleAudited<uint64_t>("LibKernel::KernelReadTsc"),
 HleAudited<uint64_t>("LibKernel::KernelGetTscFrequency"),
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<int>("LibKernel::PthreadGetthreadid"),
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<int,void (*)()>("LibC::atexit"),
#endif
#if defined(KYTY_FEX_GUEST)
 // main: LibC::InitEnvParams aliases Loader::EntryParams, same argc@0/pad@4/argv@8 header as the audited struct.
 HleAudited<void,const Loader::EntryParams*>("LibC::init_env"),
 HleAudited<int>("LibKernel::getargc"), HleAudited<const char**>("LibKernel::getargv"),
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<int,Libs::LibKernel::Pthread*,const Libs::LibKernel::PthreadAttr*,Libs::LibKernel::pthread_entry_func_t,void*,const char*>("LibKernel::PthreadCreate"),
 HleAudited<int,Libs::LibKernel::Pthread*,const Libs::LibKernel::PthreadAttr*,Libs::LibKernel::pthread_entry_func_t,void*>("Posix::pthread_create"),
 HleAudited<int,Libs::LibKernel::Pthread,void**>("LibKernel::PthreadJoin"),
 HleAudited<int,Libs::LibKernel::Pthread,void**>("Posix::pthread_join"),
#if defined(KYTY_FEX_GUEST)
 HleAudited<int,Libs::LibKernel::Pthread>("Posix::pthread_detach"),
#endif
 HleAudited<void,void*>("LibKernel::PthreadExit"),
 HleAudited<void,void*>("Posix::pthread_exit"),
 HleAudited<Libs::LibKernel::Pthread>("LibKernel::PthreadSelf"),
 HleAudited<Libs::LibKernel::Pthread>("Posix::pthread_self"),
 HleAudited<int,Libs::LibKernel::Pthread,Libs::LibKernel::PthreadAttr*>("LibKernel::PthreadAttrGet"),
 HleAudited<int,Libs::LibKernel::Pthread,Libs::LibKernel::PthreadAttr*>("Posix::pthread_attr_get_np"),
#endif
#if defined(KYTY_FEX_GUEST)
 HleAudited<void>("LibKernel::PthreadYield"),
 HleAudited<int,Libs::LibKernel::Pthread,Libs::LibKernel::KernelCpumask>("LibKernel::PthreadSetaffinity"),
 HleAudited<int,Libs::LibKernel::Pthread,int>("LibKernel::PthreadSetprio"),
 HleAudited<int,Libs::LibKernel::Pthread,int*,Libs::LibKernel::KernelSchedParam*>("Posix::pthread_getschedparam"),
 HleAudited<int,Libs::LibKernel::Pthread,int,const Libs::LibKernel::KernelSchedParam*>("Posix::pthread_setschedparam"),
 HleAudited<int,Libs::LibKernel::Pthread,const char*>("LibKernel::PthreadRename"),
 HleAudited<int,Libs::LibKernel::KernelUseconds>("LibKernel::KernelUsleep"),
#endif
 HleAudited<int,Libs::LibKernel::PthreadAttr*>("Posix::pthread_attr_init"),
 HleAudited<int,Libs::LibKernel::PthreadAttr*>("Posix::pthread_attr_destroy"),
 HleAudited<int,const Libs::LibKernel::PthreadAttr*,int*>("Posix::pthread_attr_getdetachstate"),
 HleAudited<int,const Libs::LibKernel::PthreadAttr*,size_t*>("Posix::pthread_attr_getguardsize"),
 HleAudited<int,const Libs::LibKernel::PthreadAttr*,int*>("Posix::pthread_attr_getinheritsched"),
 HleAudited<int,const Libs::LibKernel::PthreadAttr*,Libs::LibKernel::KernelSchedParam*>("Posix::pthread_attr_getschedparam"),
 HleAudited<int,const Libs::LibKernel::PthreadAttr*,int*>("Posix::pthread_attr_getschedpolicy"),
 HleAudited<int,const Libs::LibKernel::PthreadAttr*,void**,size_t*>("Posix::pthread_attr_getstack"),
 HleAudited<int,const Libs::LibKernel::PthreadAttr*,size_t*>("Posix::pthread_attr_getstacksize"),
 HleAudited<int,Libs::LibKernel::PthreadAttr*,int>("Posix::pthread_attr_setdetachstate"),
 HleAudited<int,Libs::LibKernel::PthreadAttr*,size_t>("Posix::pthread_attr_setguardsize"),
 HleAudited<int,Libs::LibKernel::PthreadAttr*,int>("Posix::pthread_attr_setinheritsched"),
 HleAudited<int,Libs::LibKernel::PthreadAttr*,const Libs::LibKernel::KernelSchedParam*>("Posix::pthread_attr_setschedparam"),
 HleAudited<int,Libs::LibKernel::PthreadAttr*,int>("Posix::pthread_attr_setschedpolicy"),
 HleAudited<int,Libs::LibKernel::PthreadAttr*,void*,size_t>("Posix::pthread_attr_setstack"),
 HleAudited<int,Libs::LibKernel::PthreadAttr*,size_t>("Posix::pthread_attr_setstacksize"),
 HleAudited<int,int64_t*,const char*>("EventQueue::KernelCreateEqueue"),
 HleAudited<int,int64_t,Libs::LibKernel::EventQueue::KernelEvent*,int,int*,const Libs::LibKernel::KernelUseconds*>("EventQueue::KernelWaitEqueue"),
 HleAudited<int,int32_t,Libs::LibKernel::KernelTimespec*>("LibKernel::KernelClockGettime"),
 HleAudited<int,size_t,size_t,int,int64_t*>("Memory::KernelAllocateMainDirectMemory"),
 HleAudited<int,size_t*>("Memory::KernelAvailableFlexibleMemorySize"),
 HleAudited<int,size_t*>("Memory::KernelConfiguredFlexibleMemorySize"),
 HleAudited<void*,void*,int,size_t>("LibcInternal::memset"),
 HleAudited<void*,void*,const void*,size_t>("LibcInternal::memcpy"),
 HleAudited<size_t,const char*>("LibcInternal::strlen"),
 HleAudited<int,const char*,const char*>("LibcInternal::strcmp"),
 HleAudited<int,const char*,const char*,size_t>("LibcInternal::strncmp"),
 HleAudited<char*,char*,const char*,size_t>("LibcInternal::strncpy"),
 HleAudited<char*,const char*,const char*>("LibcInternal::strstr"),

 HleAudited<int,Libs::LibKernel::PthreadAttr*>("LibKernel::PthreadAttrInit"),
 HleAudited<int,Libs::LibKernel::PthreadAttr*>("LibKernel::PthreadAttrDestroy"),
 HleAudited<int,const Libs::LibKernel::PthreadAttr*,uint64_t*>("LibKernel::PthreadAttrGetaffinity"),
 HleAudited<int,const Libs::LibKernel::PthreadAttr*,int*>("LibKernel::PthreadAttrGetdetachstate"),
 HleAudited<int,const Libs::LibKernel::PthreadAttr*,size_t*>("LibKernel::PthreadAttrGetguardsize"),
 HleAudited<int,const Libs::LibKernel::PthreadAttr*,int*>("LibKernel::PthreadAttrGetinheritsched"),
 HleAudited<int,const Libs::LibKernel::PthreadAttr*,Libs::LibKernel::KernelSchedParam*>("LibKernel::PthreadAttrGetschedparam"),
 HleAudited<int,const Libs::LibKernel::PthreadAttr*,int*>("LibKernel::PthreadAttrGetschedpolicy"),
 HleAudited<int,const Libs::LibKernel::PthreadAttr*,int*>("LibKernel::PthreadAttrGetsolosched"),
 HleAudited<int,const Libs::LibKernel::PthreadAttr*,void**,size_t*>("LibKernel::PthreadAttrGetstack"),
 HleAudited<int,const Libs::LibKernel::PthreadAttr*,void**>("LibKernel::PthreadAttrGetstackaddr"),
 HleAudited<int,const Libs::LibKernel::PthreadAttr*,size_t*>("LibKernel::PthreadAttrGetstacksize"),
 HleAudited<int,Libs::LibKernel::PthreadAttr*,uint64_t>("LibKernel::PthreadAttrSetaffinity"),
 HleAudited<int,Libs::LibKernel::PthreadAttr*,int>("LibKernel::PthreadAttrSetdetachstate"),
 HleAudited<int,Libs::LibKernel::PthreadAttr*,size_t>("LibKernel::PthreadAttrSetguardsize"),
 HleAudited<int,Libs::LibKernel::PthreadAttr*,int>("LibKernel::PthreadAttrSetinheritsched"),
 HleAudited<int,Libs::LibKernel::PthreadAttr*,const Libs::LibKernel::KernelSchedParam*>("LibKernel::PthreadAttrSetschedparam"),
 HleAudited<int,Libs::LibKernel::PthreadAttr*,int>("LibKernel::PthreadAttrSetschedpolicy"),
 HleAudited<int,Libs::LibKernel::PthreadAttr*,int>("LibKernel::PthreadAttrSetsolosched"),
 HleAudited<int,Libs::LibKernel::PthreadAttr*,void*,size_t>("LibKernel::PthreadAttrSetstack"),
 HleAudited<int,Libs::LibKernel::PthreadAttr*,void*>("LibKernel::PthreadAttrSetstackaddr"),
 HleAudited<int,Libs::LibKernel::PthreadAttr*,size_t>("LibKernel::PthreadAttrSetstacksize"),
 {"LibC::cxa_atexit", {"int", "scalar", false, 4}, {{{"void (*)(void *)", "callback", false, 8}, {"void *", "pointer", false, 8}, {"void *", "pointer", false, 8}}}, 3},
 {"LibC::cxa_finalize", {"void", "void", false, 0}, {{{"void *", "pointer", false, 8}}}, 1},
 {"LibKernel::KernelGetGPI", {"unsigned long long", "scalar", false, 8}, {{}}, 0},
 {"LibKernel::KernelGetProcParam", {"void *", "pointer", false, 8}, {{}}, 0},
 {"LibKernel::KernelIsTrinityMode", {"int", "scalar", false, 4}, {{}}, 0},
 {"LibKernel::KernelRtldSetApplicationHeapAPI", {"void", "void", false, 0}, {{{"void **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::KernelSetThreadAtexitCount", {"void", "void", false, 0}, {{{"int (*)(int)", "callback", false, 8}}}, 1},
 {"LibKernel::KernelSetThreadAtexitReport", {"void", "void", false, 0}, {{{"void (*)(int)", "callback", false, 8}}}, 1},
 {"LibKernel::KernelSetThreadDtors", {"void", "void", false, 0}, {{{"void (*)()", "callback", false, 8}}}, 1},
 {"LibKernel::PthreadCondBroadcast", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadCondPrivate **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::PthreadCondDestroy", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadCondPrivate **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::PthreadCondInit", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadCondPrivate **", "nested_pointer", false, 8}, {"Libs::LibKernel::PthreadCondattrPrivate *const *", "nested_pointer", true, 8}, {"const char *", "pointer", true, 8}}}, 3},
 {"LibKernel::PthreadCondSignal", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadCondPrivate **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::PthreadCondTimedwait", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadCondPrivate **", "nested_pointer", false, 8}, {"Libs::LibKernel::PthreadMutexPrivate **", "nested_pointer", false, 8}, {"unsigned int", "scalar", false, 4}}}, 3},
 {"LibKernel::PthreadCondWait", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadCondPrivate **", "nested_pointer", false, 8}, {"Libs::LibKernel::PthreadMutexPrivate **", "nested_pointer", false, 8}}}, 2},
 {"LibKernel::PthreadCondattrDestroy", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadCondattrPrivate **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::PthreadCondattrInit", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadCondattrPrivate **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::PthreadGetspecific", {"void *", "pointer", false, 8}, {{{"int", "scalar", false, 4}}}, 1},
 {"LibKernel::PthreadKeyCreate", {"int", "scalar", false, 4}, {{{"int *", "pointer", false, 8}, {"void (*)(void *)", "callback", false, 8}}}, 2},
 {"LibKernel::PthreadKeyDelete", {"int", "scalar", false, 4}, {{{"int", "scalar", false, 4}}}, 1},
 {"LibKernel::PthreadMutexDestroy", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexPrivate **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::PthreadMutexInit", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexPrivate **", "nested_pointer", false, 8}, {"Libs::LibKernel::PthreadMutexattrPrivate *const *", "nested_pointer", true, 8}, {"const char *", "pointer", true, 8}}}, 3},
 {"LibKernel::PthreadMutexLock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexPrivate **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::PthreadMutexTimedlock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexPrivate **", "nested_pointer", false, 8}, {"unsigned int", "scalar", false, 4}}}, 2},
 {"LibKernel::PthreadMutexTrylock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexPrivate **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::PthreadMutexUnlock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexPrivate **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::PthreadMutexattrDestroy", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexattrPrivate **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::PthreadMutexattrGetprotocol", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexattrPrivate **", "nested_pointer", false, 8}, {"int *", "pointer", false, 8}}}, 2},
 {"LibKernel::PthreadMutexattrInit", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexattrPrivate **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::PthreadMutexattrSetprotocol", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexattrPrivate **", "nested_pointer", false, 8}, {"int", "scalar", false, 4}}}, 2},
 {"LibKernel::PthreadMutexattrSettype", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexattrPrivate **", "nested_pointer", false, 8}, {"int", "scalar", false, 4}}}, 2},
 {"LibKernel::PthreadRwlockDestroy", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockPrivate **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::PthreadRwlockInit", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockPrivate **", "nested_pointer", false, 8}, {"Libs::LibKernel::PthreadRwlockattrPrivate *const *", "nested_pointer", true, 8}, {"const char *", "pointer", true, 8}}}, 3},
 {"LibKernel::PthreadRwlockRdlock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockPrivate **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::PthreadRwlockTimedrdlock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockPrivate **", "nested_pointer", false, 8}, {"unsigned int", "scalar", false, 4}}}, 2},
 {"LibKernel::PthreadRwlockTimedwrlock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockPrivate **", "nested_pointer", false, 8}, {"unsigned int", "scalar", false, 4}}}, 2},
 {"LibKernel::PthreadRwlockTryrdlock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockPrivate **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::PthreadRwlockTrywrlock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockPrivate **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::PthreadRwlockUnlock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockPrivate **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::PthreadRwlockWrlock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockPrivate **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::PthreadRwlockattrDestroy", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockattrPrivate **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::PthreadRwlockattrInit", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockattrPrivate **", "nested_pointer", false, 8}}}, 1},
 {"LibKernel::PthreadRwlockattrSettype", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockattrPrivate **", "nested_pointer", false, 8}, {"int", "scalar", false, 4}}}, 2},
 {"LibKernel::PthreadSetspecific", {"int", "scalar", false, 4}, {{{"int", "scalar", false, 4}, {"void *", "pointer", false, 8}}}, 2},
 {"LibKernel::tls_get_addr", {"void *", "pointer", false, 8}, {{{"Libs::LibKernel::TlsInfo *", "pointer", false, 8}}}, 1},
 {"LibcInternalExt::LibcHeapGetTraceInfo", {"void", "void", false, 0}, {{{"Libs::LibcInternalExt::Info *", "pointer", false, 8}}}, 1},
 {"Memory::KernelAllocateDirectMemory", {"int", "scalar", false, 4}, {{{"long long", "scalar", false, 8}, {"long long", "scalar", false, 8}, {"unsigned long", "scalar", false, 8}, {"unsigned long", "scalar", false, 8}, {"int", "scalar", false, 4}, {"long long *", "pointer", false, 8}}}, 6},
 {"Memory::KernelGetDirectMemorySize", {"unsigned long", "scalar", false, 8}, {{}}, 0},
 {"Memory::KernelIsAddressSanitizerEnabled", {"int", "scalar", false, 4}, {{}}, 0},
 {"Memory::KernelMapDirectMemory", {"int", "scalar", false, 4}, {{{"void **", "nested_pointer", false, 8}, {"unsigned long", "scalar", false, 8}, {"int", "scalar", false, 4}, {"int", "scalar", false, 4}, {"long long", "scalar", false, 8}, {"unsigned long", "scalar", false, 8}}}, 6},
 {"Memory::KernelMapNamedDirectMemory", {"int", "scalar", false, 4}, {{{"void **", "nested_pointer", false, 8}, {"unsigned long", "scalar", false, 8}, {"int", "scalar", false, 4}, {"int", "scalar", false, 4}, {"long long", "scalar", false, 8}, {"unsigned long", "scalar", false, 8}, {"const char *", "pointer", true, 8}}}, 7},
 {"Posix::pthread_cond_broadcast", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadCondPrivate **", "nested_pointer", false, 8}}}, 1},
 {"Posix::pthread_cond_destroy", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadCondPrivate **", "nested_pointer", false, 8}}}, 1},
 {"Posix::pthread_cond_init", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadCondPrivate **", "nested_pointer", false, 8}, {"Libs::LibKernel::PthreadCondattrPrivate *const *", "nested_pointer", true, 8}}}, 2},
 {"Posix::pthread_cond_signal", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadCondPrivate **", "nested_pointer", false, 8}}}, 1},
 {"Posix::pthread_cond_timedwait", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadCondPrivate **", "nested_pointer", false, 8}, {"Libs::LibKernel::PthreadMutexPrivate **", "nested_pointer", false, 8}, {"const Libs::LibKernel::KernelTimespec *", "pointer", true, 8}}}, 3},
 {"Posix::pthread_cond_wait", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadCondPrivate **", "nested_pointer", false, 8}, {"Libs::LibKernel::PthreadMutexPrivate **", "nested_pointer", false, 8}}}, 2},
 {"Posix::pthread_condattr_destroy", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadCondattrPrivate **", "nested_pointer", false, 8}}}, 1},
 {"Posix::pthread_condattr_init", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadCondattrPrivate **", "nested_pointer", false, 8}}}, 1},
 {"Posix::pthread_condattr_setclock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadCondattrPrivate **", "nested_pointer", false, 8}, {"int", "scalar", false, 4}}}, 2},
 {"Posix::pthread_getspecific", {"void *", "pointer", false, 8}, {{{"int", "scalar", false, 4}}}, 1},
 {"Posix::pthread_key_create", {"int", "scalar", false, 4}, {{{"int *", "pointer", false, 8}, {"void (*)(void *)", "callback", false, 8}}}, 2},
 {"Posix::pthread_key_delete", {"int", "scalar", false, 4}, {{{"int", "scalar", false, 4}}}, 1},
 {"Posix::pthread_mutex_destroy", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexPrivate **", "nested_pointer", false, 8}}}, 1},
 {"Posix::pthread_mutex_init", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexPrivate **", "nested_pointer", false, 8}, {"Libs::LibKernel::PthreadMutexattrPrivate *const *", "nested_pointer", true, 8}}}, 2},
 {"Posix::pthread_mutex_lock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexPrivate **", "nested_pointer", false, 8}}}, 1},
 {"Posix::pthread_mutex_timedlock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexPrivate **", "nested_pointer", false, 8}, {"const Libs::LibKernel::KernelTimespec *", "pointer", true, 8}}}, 2},
 {"Posix::pthread_mutex_trylock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexPrivate **", "nested_pointer", false, 8}}}, 1},
 {"Posix::pthread_mutex_unlock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexPrivate **", "nested_pointer", false, 8}}}, 1},
 {"Posix::pthread_mutexattr_destroy", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexattrPrivate **", "nested_pointer", false, 8}}}, 1},
 {"Posix::pthread_mutexattr_getprotocol", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexattrPrivate **", "nested_pointer", false, 8}, {"int *", "pointer", false, 8}}}, 2},
 {"Posix::pthread_mutexattr_init", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexattrPrivate **", "nested_pointer", false, 8}}}, 1},
 {"Posix::pthread_mutexattr_setprotocol", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexattrPrivate **", "nested_pointer", false, 8}, {"int", "scalar", false, 4}}}, 2},
 {"Posix::pthread_mutexattr_settype", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadMutexattrPrivate **", "nested_pointer", false, 8}, {"int", "scalar", false, 4}}}, 2},
 {"Posix::pthread_once", {"int", "scalar", false, 4}, {{{"void *", "pointer", false, 8}, {"void (*)()", "callback", false, 8}}}, 2},
 {"Posix::pthread_rwlock_destroy", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockPrivate **", "nested_pointer", false, 8}}}, 1},
 {"Posix::pthread_rwlock_init", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockPrivate **", "nested_pointer", false, 8}, {"Libs::LibKernel::PthreadRwlockattrPrivate *const *", "nested_pointer", true, 8}}}, 2},
 {"Posix::pthread_rwlock_rdlock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockPrivate **", "nested_pointer", false, 8}}}, 1},
 {"Posix::pthread_rwlock_tryrdlock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockPrivate **", "nested_pointer", false, 8}}}, 1},
 {"Posix::pthread_rwlock_trywrlock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockPrivate **", "nested_pointer", false, 8}}}, 1},
 {"Posix::pthread_rwlock_unlock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockPrivate **", "nested_pointer", false, 8}}}, 1},
 {"Posix::pthread_rwlock_wrlock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockPrivate **", "nested_pointer", false, 8}}}, 1},
 {"Posix::pthread_setspecific", {"int", "scalar", false, 4}, {{{"int", "scalar", false, 4}, {"void *", "pointer", false, 8}}}, 2},
 // Internal pthread helpers already exercised by the inherited fixtures; they add no export registration.
 {"LibKernel::PthreadCondTimedwaitAbs", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadCondPrivate **", "nested_pointer", false, 8}, {"Libs::LibKernel::PthreadMutexPrivate **", "nested_pointer", false, 8}, {"const Libs::LibKernel::KernelTimespec *", "pointer", true, 8}}}, 3},
 {"LibKernel::PthreadCondattrSetclock", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadCondattrPrivate **", "nested_pointer", false, 8}, {"int", "scalar", false, 4}}}, 2},
 {"LibKernel::PthreadRwlockattrGettype", {"int", "scalar", false, 4}, {{{"Libs::LibKernel::PthreadRwlockattrPrivate **", "nested_pointer", false, 8}, {"int *", "pointer", false, 8}}}, 2},
#if defined(KYTY_FEX_GUEST)
 HleAudited<void,uint32_t>("LibKernel::KernelSetGPO"),
 HleAudited<int>("LibKernel::getpid"),
 HleAudited<int,Libs::SystemService::SystemServiceDisplaySafeAreaInfo*>("SystemService::SystemServiceGetDisplaySafeAreaInfo"),
 HleAudited<int,int,char*,size_t>("SystemService::SystemServiceParamGetString"),
 HleAudited<int,int>("AudioOut::AudioOutClose"),
 HleAudited<int,int,int,int,uint32_t,uint32_t,uint32_t>("AudioOut::AudioOutOpen"),
 HleAudited<int,uintptr_t>("AudioOut2::AudioOut2UserDestroy"),
 HleAudited<int,int>("Controller::PadClose"),
 HleAudited<int,int>("Controller::PadResetOrientation"),
 HleAudited<int,int,bool>("Controller::PadSetMotionSensorState"),
 HleAudited<uint16_t,uint16_t>("LibNet::NetHtons"),
 HleAudited<int,int>("LibNet::NetPoolDestroy"),
 HleAudited<int,int>("LibNet::NetResolverDestroy"),
 HleAudited<int,int,const char*,const char*,uint64_t>("LibHttp2::Http2CreateRequestWithURL"),
 HleAudited<int,Libs::LibHttp::SceHttpUriElement*,const char*,void*,size_t*,size_t>("LibHttp::HttpUriParse"),
#if defined(KYTY_FEX_GUEST)
 HleAudited<int,volatile void*,int32_t>("Posix::KernelSyncOnAddressWake"),
#endif
 HleAudited<int,int,const char*,void*>("LibNet::NetInetPton"),
#if defined(KYTY_FEX_GUEST)
 HleAudited<int*>("LibNet::GetNetErrorAddr"),
 HleAudited<int,int,int,int,const void*,uint32_t>("LibNet::NetSetsockopt"),
 HleAudited<int,const char*,int,int,int>("LibNet::NetSocket"),
 HleAudited<int,int>("LibNet::NetSocketClose"),
 HleAudited<int,const Libs::LibKernel::KernelTimespec*,Libs::LibKernel::KernelTimespec*>("LibKernel::KernelNanosleep"),
 HleAudited<unsigned int,unsigned int>("LibKernel::KernelSleep"),
 HleAudited<int,const Libs::LibKernel::KernelTimespec*,Libs::LibKernel::KernelTimespec*>("nanosleep"),
#endif
 HleAudited<int,int,const char*,int,int>("LibHttp2::Http2CreateTemplate"),
 HleAudited<int,int,int>("LibHttp2::Http2SetAuthEnabled"),
 HleAudited<int,int,uint32_t>("LibHttp2::Http2SetConnectTimeOut"),
 HleAudited<int,int,uint32_t>("LibHttp2::Http2SetRecvTimeOut"),
 HleAudited<int,int,uint32_t>("LibHttp2::Http2SetSendTimeOut"),
 HleAudited<int,int,uint32_t>("LibHttp2::Http2SslDisableOption"),
 HleAudited<int,int,uint32_t>("LibHttp2::Http2SslEnableOption"),
 HleAudited<int,void*,size_t>("LibRandom::RandomGetRandomNumber"),
 HleAudited<int,uint32_t,uint32_t,uint64_t,uint32_t*>("Ajm::AjmInstanceCreate"),
 HleAudited<int,uint32_t,uint32_t>("Ajm::AjmInstanceDestroy"),
#if defined(KYTY_FEX_GUEST)
 HleAudited<int,int>("FileSystem::KernelFsync"),
#endif
 HleAudited<int64_t,int,const void*,size_t>("FileSystem::KernelWrite"),
 HleAudited<int,int64_t,int64_t,int64_t*,Libs::LibKernel::KernelTimesec*,int32_t*>("LibKernel::KernelConvertLocaltimeToUtc"),
 HleAudited<int,int64_t,int64_t*,Libs::LibKernel::KernelTimesec*,uint64_t*>("LibKernel::KernelConvertUtcToLocaltime"),
 HleAudited<int,int64_t,size_t>("Memory::KernelCheckedReleaseDirectMemory"),
 HleAudited<int,int64_t,size_t>("Memory::KernelReleaseDirectMemory"),
 HleAudited<int,uint64_t,size_t>("Memory::KernelMunmap"),
 HleAudited<int,int>("LibHttp2::Http2AbortRequest"),
 HleAudited<int,int>("LibHttp2::Http2DeleteRequest"),
 HleAudited<int,int>("LibHttp2::Http2DeleteTemplate"),
 HleAudited<int,int,int*>("LibHttp2::Http2GetStatusCode"),
 HleAudited<int,int,const void*,size_t>("LibHttp2::Http2SendRequest"),
 HleAudited<int,int,uint64_t>("LibHttp2::Http2SetRequestContentLength"),
 HleAudited<int,int>("LibHttp2::Http2Term"),
 HleAudited<int,int,Libs::Network::Net::NetMemoryPoolStats*>("Ssl::SslGetMemoryPoolStats"),
 HleAudited<int,int>("Ssl::SslTerm"),
 HleAudited<int>("MsgDialog::MsgDialogInitialize"),
 HleAudited<int>("MsgDialog::MsgDialogTerminate"),
 HleAudited<int>("MsgDialog::MsgDialogUpdateStatus"),
 HleAudited<int>("WebBrowserDialog::WebBrowserDialogGetStatus"),
 HleAudited<int,uint32_t>("Gen5::AgcDebugRaiseException"),
 HleAudited<int>("Gen5Driver::Agc::AgcDriverRegisterResource"),
 HleAudited<int>("Gen5Driver::AgcDriverAgrSubmit"),
 HleAudited<int,int>("AudioIn::AudioInGetSilentState"),
 HleAudited<int,uint32_t,Libs::Ime::KeyboardInfo*>("ImeKeyboardGetInfo"),
 HleAudited<int,int32_t,Libs::Ime::KeyboardResourceIdArray*>("ImeKeyboardGetResourceId"),
 HleAudited<int>("ImeDialog::ImeDialogAbort"),
 HleAudited<int>("ImeDialog::ImeDialogGetStatus"),
 HleAudited<int,Libs::Dialog::ImeDialog::Result*>("ImeDialog::ImeDialogGetResult"),
 HleAudited<int>("ImeDialog::ImeDialogTerm"),
 HleAudited<int>("SystemService::SystemServiceDisableMusicPlayer"),
 HleAudited<int>("SystemService::sceSystemServiceReenableMusicPlayer"),
 HleAudited<int>("SystemService::SystemServiceDisableNoticeScreenSkipFlagAutoSet"),
 HleAudited<int>("SystemService::SystemServiceSetNoticeScreenSkipFlag"),
 HleAudited<int>("SystemService::SystemServicePowerTick"),
 HleAudited<int>("SystemService::SystemServiceShowControllerSettings"),
 HleAudited<int>("SystemService::SystemServiceOpenChallengeActivity"),
 HleAudited<int>("SystemService::SystemServiceLaunchPlayerDialog"),
 HleAudited<void>("SystemService::SystemServiceInitializePlayerDialogParam"),
 HleAudited<int,const void*>("SystemService::SystemServiceReportAbnormalTermination"),
 HleAudited<int,int>("Controller::PadResetLightBar"),
 HleAudited<int,int32_t>("Mouse::MouseClose"),
 HleAudited<int,uint32_t>("Ajm::AjmFinalize"),
 HleAudited<int,uint32_t,uint32_t>("Ajm::AjmModuleUnregister"),
 HleAudited<int,uint32_t>("Acm::AcmContextDestroy"),
 HleAudited<uint32_t,uint32_t>("Gen5::AgcCbSetShRegisterRangeDirectGetSize"),
 HleAudited<void,int,int>("LibKernel::KernelDebugRaiseException"),
 HleAudited<void,int,int>("LibKernel::KernelDebugRaiseExceptionOnReleaseMode"),
 HleAudited<int,int,uint32_t*>("NpManager::NpGetNpReachabilityState"),
 HleAudited<int,int,uint32_t*>("NpManager::NpGetState"),
 HleAudited<int,int,int*>("LibRemoteplay::RemoteplayGetConnectionStatus"),
 HleAudited<double,int64_t,int64_t>("LibC::libc_difftime"),
 HleAudited<int,int,const Libs::LibGameUpdate::GameUpdateCheckParam*,Libs::LibGameUpdate::GameUpdateCheckResult*>("LibGameUpdate::GameUpdateCheck"),
 HleAudited<int>("LibGameUpdate::GameUpdateCreateRequest"),
 HleAudited<int,int>("LibGameUpdate::GameUpdateDeleteRequest"),
 HleAudited<int,uint32_t,const void*,Libs::LibGameUpdate::GameUpdateAddcontVersionInfo*>("LibGameUpdate::GameUpdateGetAddcontLatestVersion"),
 HleAudited<int>("LibGameUpdate::GameUpdateInitialize"),
 HleAudited<int>("LibGameUpdate::GameUpdateTerminate"),
 HleAudited<Libs::LibJson2::JsonInitParameter2*,Libs::LibJson2::JsonInitParameter2*>("LibJson2::JsonInitParameter2Ctor"),
 HleAudited<void,Libs::LibJson2::JsonInitParameter2*,void*,void*>("LibJson2::JsonInitParameter2SetAllocator"),
 HleAudited<void,Libs::LibJson2::JsonInitParameter2*,size_t>("LibJson2::JsonInitParameter2SetFileBufferSize"),
 HleAudited<void,void*>("LibJson2::JsonInitializerDtor"),
 HleAudited<int,void*,const Libs::LibJson2::JsonInitParameter2*>("LibJson2::JsonInitializerInitialize"),
 HleAudited<void,void*>("LibJson2::JsonMemAllocatorDtor"),
 HleAudited<size_t,const Libs::LibJson2::JsonString*>("LibJson2::JsonStringLength"),
 HleAudited<uint16_t,uint16_t>("LibNet::NetNtohs"),
 HleAudited<int,const void*>("LibNpAuth::NpAuthCreateAsyncRequest"),
 HleAudited<int,int>("LibNpAuth::NpAuthDeleteRequest"),
 HleAudited<int,int,const Libs::LibNpAuth::NpAuthGetAuthorizationCodeParameterV3*,void*,int*>("LibNpAuth::NpAuthGetAuthorizationCodeV3"),
 HleAudited<int,int,const Libs::LibNpAuth::NpAuthGetIdTokenParameterV3*,void*>("LibNpAuth::NpAuthGetIdTokenV3"),
 HleAudited<int,int,int*>("LibNpAuth::NpAuthWaitAsync"),
 HleAudited<int,uint32_t,const Libs::LibNpEntitlementAccess::NpUnifiedEntitlementLabel*,Libs::LibNpEntitlementAccess::NpEntitlementAccessAddcontEntitlementInfo*>("LibNpEntitlementAccess::NpEntitlementAccessGetAddcontEntitlementInfo"),
 HleAudited<int,uint32_t,const Libs::LibNpEntitlementAccess::NpUnifiedEntitlementLabel*,Libs::LibNpEntitlementAccess::NpEntitlementAccessEntitlementKey*>("LibNpEntitlementAccess::NpEntitlementAccessGetEntitlementKey"),
 HleAudited<int,uint32_t*>("LibNpEntitlementAccess::NpEntitlementAccessGetSkuFlag"),
 HleAudited<int,Libs::LibNpGameIntent::NpGameIntentInfo*>("LibNpGameIntent::NpGameIntentReceiveIntent"),
 HleAudited<int>("LibNpGameIntent::NpGameIntentTerminate"),
 HleAudited<int,int>("LibNpTrophy2::NpTrophy2DestroyContext"),
 HleAudited<int,int,int,void*,size_t*>("LibNpTrophy2::NpTrophy2GetGameIcon"),
 HleAudited<int,int,int,Libs::LibNpTrophy2::NpTrophy2GameDetails*,Libs::LibNpTrophy2::NpTrophy2GameData*>("LibNpTrophy2::NpTrophy2GetGameInfo"),
 HleAudited<int,int,int,int,void*,size_t*>("LibNpTrophy2::NpTrophy2GetGroupIcon"),
 HleAudited<int,int,int,int,Libs::LibNpTrophy2::NpTrophy2GroupDetails*,Libs::LibNpTrophy2::NpTrophy2GroupData*>("LibNpTrophy2::NpTrophy2GetGroupInfo"),
 HleAudited<int,int,int,int,void*,size_t*>("LibNpTrophy2::NpTrophy2GetTrophyIcon"),
 HleAudited<int,int,int,int,Libs::LibNpTrophy2::NpTrophy2Details*,Libs::LibNpTrophy2::NpTrophy2Data*>("LibNpTrophy2::NpTrophy2GetTrophyInfo"),
 HleAudited<int,void*,void*>("LibNpTrophy2::NpTrophy2RegisterUnlockCallback"),
 HleAudited<int,int>("LibNpUniversalDataSystem::NpUniversalDataSystemDestroyContext"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArray*,const void*,size_t>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArraySetBinary"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArray*,bool>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArraySetBool"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArray*,float>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArraySetFloat32"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArray*,double>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArraySetFloat64"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArray*,int32_t>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArraySetInt32"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArray*,int64_t>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArraySetInt64"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArray*,uint32_t>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArraySetUInt32"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArray*,uint64_t>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArraySetUInt64"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject*,const char*,const void*,size_t>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObjectSetBinary"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject*,const char*,bool>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObjectSetBool"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject*,const char*,float>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObjectSetFloat32"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject*,const char*,double>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObjectSetFloat64"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject*,const char*,int32_t>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObjectSetInt32"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject*,const char*,int64_t>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObjectSetInt64"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject*,const char*,uint32_t>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObjectSetUInt32"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject*,const char*,uint64_t>("LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObjectSetUInt64"),
 HleAudited<int,Libs::LibNpUniversalDataSystem::NpUniversalDataSystemMemoryStat*>("LibNpUniversalDataSystem::NpUniversalDataSystemGetMemoryStat"),
 HleAudited<int>("LibNpUniversalDataSystem::NpUniversalDataSystemTerminate"),
 HleAudited<int,int64_t>("LibNpWebApi2::NpWebApi2AbortRequest"),
 HleAudited<int,int64_t,const char*,const char*>("LibNpWebApi2::NpWebApi2AddHttpRequestHeader"),
 HleAudited<int,int,const char*,const char*,const char*,const void*,int64_t*>("LibNpWebApi2::NpWebApi2CreateRequest"),
 HleAudited<int,int64_t>("LibNpWebApi2::NpWebApi2DeleteRequest"),
 HleAudited<int,int64_t,const char*,char*,size_t>("LibNpWebApi2::NpWebApi2GetHttpResponseHeaderValue"),
 HleAudited<int,int64_t,const char*,size_t*>("LibNpWebApi2::NpWebApi2GetHttpResponseHeaderValueLength"),
 HleAudited<int,int,int,const char*,uint32_t,const void*,size_t>("LibNpWebApi2::NpWebApi2PushEventCreateFilter"),
 HleAudited<int,int,int>("LibNpWebApi2::NpWebApi2PushEventDeleteFilter"),
 HleAudited<int,int,int>("LibNpWebApi2::NpWebApi2PushEventDeleteHandle"),
 HleAudited<int,int,const void*>("LibNpWebApi2::NpWebApi2PushEventDeletePushContext"),
 HleAudited<int,int,int,void*,void*>("LibNpWebApi2::NpWebApi2PushEventRegisterCallback"),
 HleAudited<int,int,int>("LibNpWebApi2::NpWebApi2PushEventUnregisterCallback"),
 HleAudited<int,int64_t,void*,size_t>("LibNpWebApi2::NpWebApi2ReadData"),
 HleAudited<int,int64_t,const void*,size_t,Libs::LibNpWebApi2::NpWebApi2ResponseInformationOption*>("LibNpWebApi2::NpWebApi2SendRequest"),
 HleAudited<int,void*>("MsgDialog::MsgDialogGetResult"),
 HleAudited<int,int,uint32_t>("MsgDialog::MsgDialogProgressBarInc"),
 HleAudited<int,int,const char*>("MsgDialog::MsgDialogProgressBarSetMsg"),
 HleAudited<int,int,uint32_t>("MsgDialog::MsgDialogProgressBarSetValue"),
 HleAudited<int,Libs::Network::NetCtl::NetCtlNatInfo*>("NetCtl::NetCtlGetNatInfo"),
 HleAudited<int>("NpCommerceDialogInitialize"),
 HleAudited<int>("NpCommerceDialogTerminate"),
 HleAudited<int>("NpCommerceDialogUpdateStatus"),
 HleAudited<int,int64_t>("NpEntitlementAccessAbortRequest"),
 HleAudited<int,int64_t>("NpEntitlementAccessDeleteRequest"),
 HleAudited<int,Libs::LibNpEntitlementAccess::NpEntitlementAccessTransactionId*>("NpEntitlementAccessGenerateTransactionId"),
 HleAudited<int,int64_t,int32_t*,int32_t*>("NpEntitlementAccessPollConsumeEntitlement"),
 HleAudited<int,int64_t,int32_t*,Libs::LibNpEntitlementAccess::NpEntitlementAccessServiceEntitlementInfo*,uint32_t,uint32_t*,int32_t*,int32_t*>("NpEntitlementAccessPollServiceEntitlementInfoList"),
 HleAudited<int,int64_t,int32_t*,Libs::LibNpEntitlementAccess::NpEntitlementAccessUnifiedEntitlementInfo*>("NpEntitlementAccessPollUnifiedEntitlementInfo"),
 HleAudited<int,int64_t,int32_t*,Libs::LibNpEntitlementAccess::NpEntitlementAccessUnifiedEntitlementInfo*,uint32_t,uint32_t*,int32_t*,int32_t*>("NpEntitlementAccessPollUnifiedEntitlementInfoList"),
 HleAudited<int,int32_t,uint32_t,const Libs::LibNpEntitlementAccess::NpUnifiedEntitlementLabel*,const Libs::LibNpEntitlementAccess::NpEntitlementAccessTransactionId*,int32_t,int64_t*>("NpEntitlementAccessRequestConsumeUnifiedEntitlement"),
 HleAudited<int,int32_t,uint32_t,const Libs::LibNpEntitlementAccess::NpServiceEntitlementLabel*,uint32_t,const Libs::LibNpEntitlementAccess::NpEntitlementAccessRequestEntitlementInfoListParam*,int64_t*>("NpEntitlementAccessRequestServiceEntitlementInfoList"),
 HleAudited<int,int32_t,uint32_t,const Libs::LibNpEntitlementAccess::NpUnifiedEntitlementLabel*,int64_t*>("NpEntitlementAccessRequestUnifiedEntitlementInfo"),
 HleAudited<int,int32_t,uint32_t,const Libs::LibNpEntitlementAccess::NpUnifiedEntitlementLabel*,uint32_t,const Libs::LibNpEntitlementAccess::NpEntitlementAccessRequestEntitlementInfoListParam*,int64_t*>("NpEntitlementAccessRequestUnifiedEntitlementInfoList"),
 HleAudited<int,int,const Libs::Network::NpManager::NpCheckPremiumParameter*,Libs::Network::NpManager::NpCheckPremiumResult*>("NpManager::NpCheckPremium"),
 HleAudited<int>("NpManager::NpCreateRequest"),
 HleAudited<int,int>("NpManager::NpDeleteRequest"),
 HleAudited<int,int,bool*>("NpManager::NpHasSignedUp"),
 HleAudited<int,void*,void*>("NpManager::NpRegisterNpReachabilityStateCallback"),
 HleAudited<int,void*,void*>("NpManager::NpRegisterPremiumEventCallback"),
 HleAudited<int>("NpManager::NpUnregisterStateCallback"),
 HleAudited<int,void*>("NpSessionSignalingInitialize"),
 HleAudited<int>("NpSessionSignalingTerminate"),
 HleAudited<int>("PlayerInvitationDialogUpdateStatus"),
 HleAudited<int,char*,const Libs::LibRtc::Rtc::RtcTick*,int>("Rtc::RtcFormatRFC3339"),
#endif
};
constexpr bool HleSameType(const HleType& a, const HleType& b) { return a.cpp == b.cpp && std::string_view(a.shape) == b.shape && a.pointee_const == b.pointee_const && a.bytes == b.bytes; }
constexpr const HleExpected* HleExpectedFor(std::string_view name) { for (const auto& entry : hle_expected) if (entry.name == name) return &entry; return nullptr; }
#if defined(KYTY_FEX_GUEST)
constexpr const HleSignature* SemaphoreSignature(std::string_view name) {
 using namespace Libs;
#define SEMAPHORE_SIGNATURE(n, f) if(name==n) return &HleSignatureTraits<decltype(&f)>::value
 SEMAPHORE_SIGNATURE("Posix::sem_init",Posix::sem_init);
 SEMAPHORE_SIGNATURE("Posix::sem_destroy",Posix::sem_destroy);
 SEMAPHORE_SIGNATURE("Posix::sem_wait",Posix::sem_wait);
 SEMAPHORE_SIGNATURE("Posix::sem_trywait",Posix::sem_trywait);
 SEMAPHORE_SIGNATURE("Posix::sem_timedwait",Posix::sem_timedwait);
 SEMAPHORE_SIGNATURE("Posix::sem_reltimedwait_np",Posix::sem_reltimedwait_np);
 SEMAPHORE_SIGNATURE("Posix::sem_post",Posix::sem_post);
 SEMAPHORE_SIGNATURE("Posix::sem_getvalue",Posix::sem_getvalue);
 SEMAPHORE_SIGNATURE("Semaphore::PthreadSemInit",LibKernel::Semaphore::PthreadSemInit);
 SEMAPHORE_SIGNATURE("Semaphore::PthreadSemDestroy",LibKernel::Semaphore::PthreadSemDestroy);
 SEMAPHORE_SIGNATURE("Semaphore::PthreadSemWait",LibKernel::Semaphore::PthreadSemWait);
 SEMAPHORE_SIGNATURE("Semaphore::PthreadSemTrywait",LibKernel::Semaphore::PthreadSemTrywait);
 SEMAPHORE_SIGNATURE("Semaphore::PthreadSemTimedwait",LibKernel::Semaphore::PthreadSemTimedwait);
 SEMAPHORE_SIGNATURE("Semaphore::PthreadSemPost",LibKernel::Semaphore::PthreadSemPost);
 SEMAPHORE_SIGNATURE("Semaphore::PthreadSemGetvalue",LibKernel::Semaphore::PthreadSemGetvalue);
#undef SEMAPHORE_SIGNATURE
 return nullptr;
}
#endif
constexpr bool HleContractMatches(std::string_view name, const HleSignature* actual) {
#if defined(KYTY_FEX_GUEST)
 if(const auto expected=SemaphoreSignature(name)) {
  if(actual==nullptr || actual->variadic || actual->count!=expected->count || !HleSameType(actual->result,expected->result)) return false;
  for(size_t i=0;i<expected->count;++i) if(!HleSameType(actual->arguments[i],expected->arguments[i])) return false;
  return true;
 }
#endif
#if defined(KYTY_FEX_GUEST)
 if(name=="Sysmodule::SysmoduleLoadModule") return actual!=nullptr && !actual->variadic && actual->count==1 && HleSameType(actual->result,HleTypeFor<int>()) && HleSameType(actual->arguments[0],HleTypeFor<uint16_t>());
#endif
#if defined(KYTY_FEX_GUEST)
 if(name=="Sysmodule::SysmoduleLoadModule" || name=="Sysmodule::SysmoduleIsLoaded") return actual!=nullptr && !actual->variadic && actual->count==1 && HleSameType(actual->result,HleTypeFor<int>()) && HleSameType(actual->arguments[0],HleTypeFor<uint16_t>());
#endif
#if defined(KYTY_FEX_GUEST)
 if(name=="LibKernel::close") return actual!=nullptr && !actual->variadic && actual->count==1 && HleSameType(actual->result,HleTypeFor<int>()) && HleSameType(actual->arguments[0],HleTypeFor<int>());
#endif
#if defined(KYTY_FEX_GUEST)
 if(name=="LibKernel::read") return actual!=nullptr && !actual->variadic && actual->count==3 && HleSameType(actual->result,HleTypeFor<int64_t>()) && HleSameType(actual->arguments[0],HleTypeFor<int>()) && HleSameType(actual->arguments[1],HleTypeFor<void*>()) && HleSameType(actual->arguments[2],HleTypeFor<uint64_t>());
#endif
#if defined(KYTY_FEX_GUEST)
 if(name=="LibKernel::open") return actual!=nullptr && !actual->variadic && actual->count==3 && HleSameType(actual->result,HleTypeFor<int>()) && HleSameType(actual->arguments[0],HleTypeFor<const char*>()) && HleSameType(actual->arguments[1],HleTypeFor<int>()) && HleSameType(actual->arguments[2],HleTypeFor<int>());
 if(name=="LibKernel::get_error_addr") return actual!=nullptr && !actual->variadic && actual->count==0 && HleSameType(actual->result,HleTypeFor<int*>());
#endif
#if defined(KYTY_FEX_GUEST)
 if(name=="LibcInternal::snprintf") {
  if(actual==nullptr || !actual->variadic || actual->count!=15 || !HleSameType(actual->result,HleTypeFor<int>())) return false;
  for(size_t i=0;i<15;++i) if(!HleSameType(actual->arguments[i],i<7 ? HleTypeFor<uint64_t>() : HleTypeFor<SysvVec128>())) return false;
  return true;
 }
#endif
 #if defined(KYTY_FEX_GUEST)
if(name=="LibC::libc_printf") {
 if(actual==nullptr || !actual->variadic || actual->count!=15 || !HleSameType(actual->result,HleTypeFor<int>())) return false;
 for(size_t i=0;i<15;++i) if(!HleSameType(actual->arguments[i],i<7 ? HleTypeFor<uint64_t>() : HleTypeFor<SysvVec128>())) return false;
 return true;
}
#endif
const auto* expected = HleExpectedFor(name);
 if (expected == nullptr) return true;
 if (actual == nullptr || actual->variadic || actual->count != expected->count || !HleSameType(actual->result, expected->result)) return false;
 for (size_t i = 0; i < actual->count; ++i) if (!HleSameType(actual->arguments[i], expected->arguments[i])) return false;
 return true;
}

constexpr bool HleObjectMatches(std::string_view name, const HleType* type) {
 if (name == "&LibcInternal::g_need_flag") return type != nullptr && type->cpp == "unsigned int" && type->bytes == 4 && std::string_view(type->shape) == "scalar";
 if (name == "&LibC::g_need_flag") return type != nullptr && type->cpp == "unsigned int" && type->bytes == 4 && std::string_view(type->shape) == "scalar";
 if (name == "&LibKernel::g_stack_chk_guard") return type != nullptr && type->cpp == "unsigned long long" && type->bytes == 8 && std::string_view(type->shape) == "scalar";
 if (name == "&LibKernel::g_progname") return type != nullptr && type->cpp == "const char *" && type->bytes == 8 && std::string_view(type->shape) == "pointer";
 return false;
}
}
