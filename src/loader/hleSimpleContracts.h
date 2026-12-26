// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <array>
#include <cstdint>
#include <string_view>
namespace Loader {
#if defined(KYTY_FEX_GUEST) && KYTY_FEX_GUEST
inline constexpr bool kSimplePointersEnabled=true;
#else
inline constexpr bool kSimplePointersEnabled=false;
#endif
enum class PointerDirection { Input, Output, InOut };
enum class PointerExtent { Fixed, Argument, String, CountedString };
enum class PointerRetention { None };
struct SimplePointer { unsigned argument; PointerDirection direction; PointerExtent extent; uint64_t bytes; unsigned size_argument; bool nullable; bool zero_length; PointerRetention retention; };
struct SimpleContract { std::string_view name; std::array<SimplePointer, 3> pointers; unsigned count; int return_alias; bool overlap; bool return_nullable=false; };
// Explicit admissions. Types determine projection, never extent, nullability or retention.
// Argument extent: bytes is the element size (0 = raw byte count), checked against sizeof(pointee) at compile time.
inline constexpr SimpleContract simple_contracts[] = {
 {"SystemService::SystemServiceGetHdrToneMapLuminance", {{{0,PointerDirection::Output,PointerExtent::Fixed,12,0,true,false,PointerRetention::None}}},1,-1,true},
 {"SystemService::SystemServiceGetNoticeScreenSkipFlag", {{{0,PointerDirection::Output,PointerExtent::Fixed,1,0,true,false,PointerRetention::None}}},1,-1,true},
 {"Acm::AcmContextCreate", {{{0,PointerDirection::Output,PointerExtent::Fixed,4,0,false,false,PointerRetention::None}}},1,-1,true},
 {"Gen5::AgcUnknownGetFusedShaderSize", {{{0,PointerDirection::Output,PointerExtent::Fixed,16,0,false,false,PointerRetention::None},{1,PointerDirection::Input,PointerExtent::Fixed,96,0,false,false,PointerRetention::None},{2,PointerDirection::Input,PointerExtent::Fixed,96,0,false,false,PointerRetention::None}}},3,-1,true},
 {"VideoOut::VideoOutSetBufferAttribute2", {{{0,PointerDirection::Output,PointerExtent::Fixed,80,0,false,false,PointerRetention::None}}},1,-1,true},
 {"VideoOut::VideoOutGetOutputStatus", {{{1,PointerDirection::Output,PointerExtent::Fixed,48,0,true,false,PointerRetention::None}}},1,-1,true},
 {"Ampr::CommandBufferConstructor", {{{0,PointerDirection::Output,PointerExtent::Fixed,24,0,true,false,PointerRetention::None}}},1,-1,true},
 {"UserService::UserServiceGetInitialUser", {{{0,PointerDirection::Output,PointerExtent::Fixed,4,0,false,false,PointerRetention::None}}},1,-1,true},
 {"NpManager::NpGetAccountCountryA", {{{1,PointerDirection::Output,PointerExtent::Fixed,4,0,false,false,PointerRetention::None}}},1,-1,true},
 {"UserService::UserServiceGetUserName", {{{1,PointerDirection::Output,PointerExtent::Argument,0,2,false,false,PointerRetention::None}}},1,-1,true},
 {"UserService::UserServiceGetLoginUserIdList", {{{0,PointerDirection::Output,PointerExtent::Fixed,16,0,false,false,PointerRetention::None}}},1,-1,true},
 {"AppContent::AppContentInitialize", {{{0,PointerDirection::Input,PointerExtent::Fixed,32,0,true,false,PointerRetention::None},{1,PointerDirection::Output,PointerExtent::Fixed,40,0,true,false,PointerRetention::None}}},2,-1,true},
 {"AppContent::AppContentAppParamGetInt", {{{1,PointerDirection::Output,PointerExtent::Fixed,4,0,false,false,PointerRetention::None}}},1,-1,true},
 {"UserService::UserServiceGetEvent", {{{0,PointerDirection::Output,PointerExtent::Fixed,8,0,false,false,PointerRetention::None}}},1,-1,true},
 {"Http::HttpCreateConnectionWithURL", {{{1,PointerDirection::Input,PointerExtent::String,4096,0,true,false,PointerRetention::None}}},1,-1,true},
 {"Http::HttpCreateTemplate", {{{1,PointerDirection::Input,PointerExtent::String,4096,0,true,false,PointerRetention::None}}},1,-1,true},
 {"LibNet::NetPoolCreate", {{{0,PointerDirection::Input,PointerExtent::String,4096,0,false,false,PointerRetention::None}}},1,-1,true},
 {"EventQueue::KernelCreateEqueue", {{{0,PointerDirection::Output,PointerExtent::Fixed,8,0,true,false,PointerRetention::None},{1,PointerDirection::Input,PointerExtent::String,4096,0,true,false,PointerRetention::None}}},2,-1,false},
 {"LibKernel::KernelClockGettime", {{{1,PointerDirection::Output,PointerExtent::Fixed,16,0,false,false,PointerRetention::None}}},1,-1,true},
 {"Memory::KernelAllocateDirectMemory", {{{5,PointerDirection::Output,PointerExtent::Fixed,8,0,false,false,PointerRetention::None}}},1,-1,true},
 {"Memory::KernelAllocateMainDirectMemory", {{{3,PointerDirection::Output,PointerExtent::Fixed,8,0,false,false,PointerRetention::None}}},1,-1,true},
 {"Memory::KernelAvailableFlexibleMemorySize", {{{0,PointerDirection::Output,PointerExtent::Fixed,8,0,false,false,PointerRetention::None}}},1,-1,true},
 {"Memory::KernelConfiguredFlexibleMemorySize", {{{0,PointerDirection::Output,PointerExtent::Fixed,8,0,false,false,PointerRetention::None}}},1,-1,true},
 {"LibcInternal::memset", {{{0,PointerDirection::Output,PointerExtent::Argument,0,2,false,true,PointerRetention::None}}},1,0,true},
 {"LibcInternal::memcpy", {{{0,PointerDirection::Output,PointerExtent::Argument,0,2,false,true,PointerRetention::None},{1,PointerDirection::Input,PointerExtent::Argument,0,2,false,true,PointerRetention::None}}},2,0,false},
 {"LibcInternal::strlen", {{{0,PointerDirection::Input,PointerExtent::String,4096,0,false,false,PointerRetention::None}}},1,-1,true},
 {"LibcInternal::strcmp", {{{0,PointerDirection::Input,PointerExtent::String,4096,0,false,false,PointerRetention::None},{1,PointerDirection::Input,PointerExtent::String,4096,0,false,false,PointerRetention::None}}},2,-1,true},
 {"LibcInternal::strncmp", {{{0,PointerDirection::Input,PointerExtent::CountedString,4096,2,false,true,PointerRetention::None},{1,PointerDirection::Input,PointerExtent::CountedString,4096,2,false,true,PointerRetention::None}}},2,-1,true},
 {"LibcInternal::strncpy", {{{0,PointerDirection::Output,PointerExtent::Argument,0,2,false,true,PointerRetention::None},{1,PointerDirection::Input,PointerExtent::CountedString,4096,2,false,true,PointerRetention::None}}},2,0,false},
 {"LibcInternal::strstr", {{{0,PointerDirection::Input,PointerExtent::String,4096,0,false,false,PointerRetention::None},{1,PointerDirection::Input,PointerExtent::String,4096,0,false,false,PointerRetention::None}}},2,0,true,true},
 {"LibNpTrophy2::NpTrophy2CreateContext", {{{0,PointerDirection::Output,PointerExtent::Fixed,4,0,true,false,PointerRetention::None}}},1,-1,true},
 {"LibNpTrophy2::NpTrophy2CreateHandle", {{{0,PointerDirection::Output,PointerExtent::Fixed,4,0,true,false,PointerRetention::None}}},1,-1,true},
 {"LibNpUniversalDataSystem::NpUniversalDataSystemInitialize", {{{0,PointerDirection::Input,PointerExtent::Fixed,16,0,true,false,PointerRetention::None}}},1,-1,true},
 {"LibNpUniversalDataSystem::NpUniversalDataSystemCreateContext", {{{0,PointerDirection::Output,PointerExtent::Fixed,4,0,true,false,PointerRetention::None}}},1,-1,true},
 {"LibNpUniversalDataSystem::NpUniversalDataSystemCreateHandle", {{{0,PointerDirection::Output,PointerExtent::Fixed,4,0,true,false,PointerRetention::None}}},1,-1,true},
 {"LibNpEntitlementAccess::NpEntitlementAccessInitialize", {{{0,PointerDirection::Input,PointerExtent::Fixed,32,0,true,false,PointerRetention::None},{1,PointerDirection::Output,PointerExtent::Fixed,32,0,true,false,PointerRetention::None}}},2,-1,true},
 {"PlayGo::PlayGoInitialize", {{{0,PointerDirection::Input,PointerExtent::Fixed,16,0,true,false,PointerRetention::None}}},1,-1,true},
 {"ContentExport::ContentExportInit2", {{{0,PointerDirection::Input,PointerExtent::Fixed,48,0,true,false,PointerRetention::None}}},1,-1,true},
 {"LibNpEntitlementAccess::NpEntitlementAccessGetAddcontEntitlementInfoList", {{{1,PointerDirection::Output,PointerExtent::Argument,28,2,true,true,PointerRetention::None},{3,PointerDirection::Output,PointerExtent::Fixed,4,0,true,false,PointerRetention::None}}},2,-1,false},
};
constexpr const SimpleContract* SimpleContractFor(std::string_view name) { for (const auto& c : simple_contracts) if (c.name == name) return &c; return nullptr; }
static_assert(SimpleContractFor("ImeKeyboardOpen") == nullptr, "retained guest callbacks require a dedicated bridge");

// shortcut: strings are capped at 4096 readable bytes, enlarge only with an observed longer-string requirement and boundary tests.
struct HleName { char text[160] {}; constexpr HleName(const char* name) { for (unsigned i=0; name[i] && i<159; ++i) text[i]=name[i]; } constexpr operator std::string_view() const { return text; } };
}
