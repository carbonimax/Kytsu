// SPDX-License-Identifier: GPL-2.0-only
// SysV x86-64 (guest) -> AAPCS64 (host) call adapter generated from each HLE function's C++ signature.
#ifndef KYTY_LOADER_HLE_ADAPTER_H_
#define KYTY_LOADER_HLE_ADAPTER_H_

#include <cstdint>
#include <cstring>
#include <tuple>
#include <type_traits>
#include <array>
#include <string_view>
#include "loader/hleSimpleContracts.h"

namespace Loader {

// 128-bit SysV vector register as passed to the VA_ARGS printf-family functions.
using SysvVec128 = float __attribute__((__vector_size__(16), __aligned__(16)));

// Guest call state at an import thunk, filled by the guest engine; results are written back to the guest.
struct SysvCall {
	uint64_t    gp[6] {};         // rdi, rsi, rdx, rcx, r8, r9
	uint64_t    xmm[8][2] {};     // xmm0..xmm7 (low 128 bits)
	uint64_t    stack_args = 0;   // guest address of the first stack argument (rsp + 8 at the thunk)
	uint64_t    memory_base = 0;
	// Set by the FEX guest dispatch only: the registers hold guest addresses, also with memory_base 0 (identity view).
	// A bridge that passes its own converted host arguments clears it.
	bool        guest_args  = false;
	uint64_t    stack0 = 0; // Explicit override for the MapNamedDirectMemory string argument.
	bool        has_stack0 = false;
	uint64_t    rax        = 0;
	uint64_t    xmm0[2] {};
	bool        sets_xmm0   = false;
	bool (*pointer)(uint64_t, uint64_t, bool, uint64_t*) = nullptr;
	const char* unsupported = nullptr; // set instead of calling when the signature cannot be adapted
#if defined(__aarch64__)
	uint8_t incoming_al = 0; // SysV vector-register upper bound, captured before RAX becomes a result.
#endif
};

using HleAdapterFn = void (*)(uint64_t host_function, SysvCall* call);

template <typename T>
inline constexpr bool kSysvScalar = std::is_integral_v<T> || std::is_enum_v<T> || std::is_pointer_v<T> ||
                                    std::is_null_pointer_v<T> || std::is_same_v<T, float> ||
                                    std::is_same_v<T, double>;

// Compiler-resolved types are inventory, never an automatic permission to call.
struct HleType { std::string_view cpp; const char* shape; bool pointee_const; size_t bytes; };
struct HleSignature { HleType result; const HleType* arguments; size_t count; bool variadic; HleAdapterFn adapter = nullptr; const SimpleContract* pointers = nullptr; };
inline bool HleSimpleBindingMatches(std::string_view name,const HleSignature* signature) { const auto* contract=kSimplePointersEnabled ? SimpleContractFor(name) : nullptr; return contract==nullptr || (signature!=nullptr && signature->pointers==contract); }
template<typename T> constexpr HleType HleTypeFor() {
 constexpr std::string_view text = __PRETTY_FUNCTION__;
 constexpr auto start = text.find("T = ") + 4;
 constexpr auto end = text.rfind(']');
 constexpr bool pointer = std::is_pointer_v<T>;
 constexpr bool callback = pointer && std::is_function_v<std::remove_pointer_t<T>>;
 constexpr bool nested = pointer && std::is_pointer_v<std::remove_pointer_t<T>>;
 constexpr const char* shape = callback ? "callback" : nested ? "nested_pointer" : pointer ? "pointer" : std::is_reference_v<T> ? "reference" : std::is_void_v<T> ? "void" : kSysvScalar<T> ? "scalar" : "aggregate";
 size_t bytes = 0;
 if constexpr (requires { sizeof(T); } && !std::is_function_v<T>) bytes = sizeof(T);
 return {text.substr(start, end - start), shape, std::is_const_v<std::remove_pointer_t<std::remove_reference_t<T>>>, bytes};
}
template<typename T> const HleType* HleObjectTypeFor(T* /*object*/) { static constexpr HleType type = HleTypeFor<T>(); return &type; }
template<typename F> struct HleSignatureTraits;
template<typename R, typename... A> struct HleSignatureFixed {
 inline static constexpr std::array<HleType, sizeof...(A)> arguments {HleTypeFor<A>()...};
 inline static constexpr HleSignature value {HleTypeFor<R>(), arguments.data(), arguments.size(), false};
};
template<typename R, typename... A> struct HleSignatureTraits<R (*)(A...)>: HleSignatureFixed<R,A...> {};
template<typename R, typename... A> struct HleSignatureTraits<R (*)(A...) noexcept>: HleSignatureFixed<R,A...> {};
template<typename R, typename... A> struct HleSignatureTraits<R (*)(A..., ...)> {
 inline static constexpr std::array<HleType, sizeof...(A)> arguments {HleTypeFor<A>()...};
 inline static constexpr HleSignature value {HleTypeFor<R>(), arguments.data(), arguments.size(), true};
};
template<typename R, typename... A> struct HleSignatureTraits<R (*)(A..., ...) noexcept>: HleSignatureTraits<R (*)(A..., ...)> {};


// Reads arguments in SysV classification order: INTEGER class from rdi..r9, SSE class from xmm0..7, then 8-byte stack slots.
class SysvArgs {
public:
	explicit SysvArgs(const SysvCall& call): m_call(call) {}

	template <typename T>
	T Next() {
		if constexpr (std::is_same_v<T, float> || std::is_same_v<T, double>) {
			const uint64_t bits = m_fp < 8 ? m_call.xmm[m_fp++][0] : Stack();
			T              value {};
			std::memcpy(&value, &bits, sizeof(T));
			return value;
		} else {
			const uint64_t raw = m_gp < 6 ? m_call.gp[m_gp++] : Stack();
			if constexpr (std::is_pointer_v<T>) {
				return reinterpret_cast<T>(raw);
			} else if constexpr (std::is_null_pointer_v<T>) {
				return nullptr;
			} else if constexpr (std::is_same_v<T, bool>) {
				return (raw & 0xffu) != 0; // SysV defines only the low byte of a bool
			} else {
				return static_cast<T>(raw); // narrower integers: the callee only owns the declared width
			}
		}
	}

bool Valid() const { return !m_failed; }

private:
	uint64_t Stack() {
		if (m_stack == 0 && m_call.has_stack0) { ++m_stack; return m_call.stack0; }
		uint64_t value=0;
  const uint64_t offset=uint64_t(m_stack++)*8;
  if(m_call.stack_args>UINT64_MAX-offset) { m_failed=true;return 0; }
  const auto guest=m_call.stack_args+offset;
  uint64_t host=0;
  if(m_call.pointer) {
   if(!m_call.pointer(guest,sizeof(value),false,&host)) { m_failed=true;return 0; }
  } else {
   if(guest>UINT64_MAX-m_call.memory_base) { m_failed=true;return 0; }
   host=guest+m_call.memory_base;
  }
  std::memcpy(&value,reinterpret_cast<const void*>(host),sizeof(value));
		return value;
	}

	const SysvCall& m_call;
	uint32_t        m_gp = 0, m_fp = 0, m_stack = 0;
 bool m_failed=false;
};

template <typename R>
void SetSysvResult(SysvCall* call, R value) {
	if constexpr (std::is_same_v<R, float> || std::is_same_v<R, double>) {
		std::memcpy(call->xmm0, &value, sizeof(R));
		call->sets_xmm0 = true;
	} else if constexpr (std::is_pointer_v<R>) {
		call->rax = reinterpret_cast<uint64_t>(value);
	} else if constexpr (std::is_null_pointer_v<R>) {
		call->rax = 0;
	} else if constexpr (std::is_same_v<R, bool>) {
		call->rax = value ? 1 : 0;
	} else if constexpr (std::is_enum_v<R>) {
		SetSysvResult(call, static_cast<std::underlying_type_t<R>>(value));
	} else if constexpr (std::is_signed_v<R>) {
		call->rax = static_cast<uint64_t>(static_cast<int64_t>(value));
	} else {
		call->rax = static_cast<uint64_t>(value);
	}
}

template <typename F>
struct HleAdapter {
	static void Call(uint64_t /*fn*/, SysvCall* call) { call->unsupported = "not a function pointer"; }
};

template <typename R, typename... A>
struct HleAdapterFixed {
	static void Call(uint64_t fn, SysvCall* call) {
		if constexpr (!((kSysvScalar<A> && ...) && (std::is_void_v<R> || kSysvScalar<R>))) {
			call->unsupported = "signature has an aggregate, reference, vector or long double parameter/return";
		} else {
			SysvArgs         args(*call);
			std::tuple<A...> values {args.template Next<A>()...}; // braced list: evaluated left to right
   if(!args.Valid()) { call->unsupported="fixed scalar stack interval/protection refused";return; }
			auto*            function = reinterpret_cast<R (*)(A...)>(fn);
			if constexpr (std::is_void_v<R>) {
				std::apply(function, values);
			} else {
				SetSysvResult(call, std::apply(function, values));
			}
		}
	}
};

template <typename R, typename... A>
struct HleAdapter<R (*)(A...)>: HleAdapterFixed<R, A...> {};
template <typename R, typename... A>
struct HleAdapter<R (*)(A...) noexcept>: HleAdapterFixed<R, A...> {};

// Native VA_CONTEXT takes the address of its overflow value; guest stack arguments require a separate validated bridge.
template <typename R, typename... A>
struct HleAdapterVariadic {
	static void Call(uint64_t /*fn*/, SysvCall* call) {
		call->unsupported = "variadic VA_CONTEXT requires a validated guest overflow area";
	}
};

template <typename R, typename... A>
struct HleAdapter<R (*)(A..., ...)>: HleAdapterVariadic<R, A...> {};
template <typename R, typename... A>
struct HleAdapter<R (*)(A..., ...) noexcept>: HleAdapterVariadic<R, A...> {};

template <typename F>
HleAdapterFn HleAdapterFor(F* /*function*/) {
	return &HleAdapter<F*>::Call;
}

template<typename F> const HleSignature* HleSignatureFor(F* /*function*/) {
 static constexpr HleSignature signature = [] { auto value = HleSignatureTraits<F*>::value; value.adapter = &HleAdapter<F*>::Call; return value; }();
 return &signature;
}

// The registration macro binds each explicit contract to its compiler-resolved function type.
template<typename F, HleName Name> struct HleSimpleAdapter;
template<typename R, typename... A, HleName Name> struct HleSimpleAdapter<R (*)(A...), Name> {
 inline static constexpr const SimpleContract* contract = SimpleContractFor(Name);
 inline static constexpr std::array<HleType,sizeof...(A)> types {HleTypeFor<A>()...};
 template<typename T> static constexpr uint64_t PointeeBytes() { if constexpr(std::is_pointer_v<T> && !std::is_void_v<std::remove_pointer_t<T>> && !std::is_function_v<std::remove_pointer_t<T>>) { if constexpr(requires { sizeof(std::remove_pointer_t<T>); }) return sizeof(std::remove_pointer_t<T>); else return 0; } else return 0; }
 inline static constexpr std::array<uint64_t,sizeof...(A)> pointees {PointeeBytes<A>()...};
 static constexpr bool Matches() {
  if (contract == nullptr) return true;
  if (!((std::is_integral_v<A> || std::is_enum_v<A> || std::is_pointer_v<A>) && ...)) return false;
  if (contract->count > contract->pointers.size()) return false;
  for (unsigned i=0;i<contract->count;++i) {
   const auto& p=contract->pointers[i];
   if (p.argument >= types.size() || p.argument>=6 || std::string_view(types[p.argument].shape)!="pointer" || p.retention!=PointerRetention::None) return false;
   if ((p.direction!=PointerDirection::Input && types[p.argument].pointee_const) || (p.direction==PointerDirection::Input && !types[p.argument].pointee_const)) return false;
   if ((p.extent==PointerExtent::Argument || p.extent==PointerExtent::CountedString) && (p.size_argument>=types.size() || p.size_argument>=6 || std::string_view(types[p.size_argument].shape)!="scalar")) return false;
   if (p.extent==PointerExtent::Argument && p.bytes!=0 && p.bytes!=pointees[p.argument]) return false;
   for (unsigned j=0;j<i;++j) if (contract->pointers[j].argument==p.argument) return false;
  }
  for(unsigned i=0;i<types.size();++i) if(std::string_view(types[i].shape)!="scalar") {
   if(std::string_view(types[i].shape)!="pointer") return false;
   bool found=false; for(unsigned j=0;j<contract->count;++j) found |= contract->pointers[j].argument==i; if(!found) return false;
  }
  return std::is_pointer_v<R> ? contract->return_alias>=0 && unsigned(contract->return_alias)<types.size() : contract->return_alias==-1;
 }
 template<size_t I=0> static bool Project(std::tuple<A...>& values,unsigned index,uint64_t host) {
  if constexpr(I==sizeof...(A)) return false;
  else { if(index==I) { using T=std::tuple_element_t<I,std::tuple<A...>>; if constexpr(std::is_pointer_v<T> && !std::is_function_v<std::remove_pointer_t<T>> && !std::is_pointer_v<std::remove_pointer_t<T>>) { if constexpr(!std::is_void_v<std::remove_pointer_t<T>>) { if(host%alignof(std::remove_pointer_t<T>)!=0) return false; } std::get<I>(values)=reinterpret_cast<T>(host); return true; } else return false; } return Project<I+1>(values,index,host); }
 }
 // The callee only sees the declared width of a size argument (SysvArgs::Next), so extents use the projected value, not the raw register.
 template<size_t I=0> static uint64_t Scalar(const std::tuple<A...>& values,unsigned index) {
  if constexpr(I==sizeof...(A)) return 0;
  else { if(index==I) { using T=std::tuple_element_t<I,std::tuple<A...>>; if constexpr(std::is_integral_v<T> || std::is_enum_v<T>) return static_cast<uint64_t>(std::get<I>(values)); else return 0; } return Scalar<I+1>(values,index); }
 }
 static void Call(uint64_t fn,SysvCall* call) {
  static_assert(Matches(),"HLE_SIMPLE_CONTRACT_TYPE_MISMATCH");
  if constexpr(contract==nullptr) { HleAdapterFixed<R,A...>::Call(fn,call); } else {
  // Arguments already converted by a bridge keep the original adapter byte-for-byte: no validation, projection or return conversion.
  if(!call->guest_args) { HleAdapterFixed<R,A...>::Call(fn,call); return; }
  if(call->pointer==nullptr) { call->unsupported="simple pointer validator missing"; return; }
  if constexpr(sizeof...(A)>6) { uint64_t host=0; if(!call->pointer(call->stack_args,(sizeof...(A)-6)*8,false,&host)) { call->unsupported="simple scalar stack unreadable"; return; } }
  SysvArgs args(*call); std::tuple<A...> values {args.template Next<A>()...};
  if(!args.Valid()) { call->unsupported="simple scalar stack interval/protection refused";return; }
  std::array<uint64_t,contract->pointers.size()> hosts {},sizes {},guests {};
  for(unsigned i=0;i<contract->count;++i) {
   const auto& p=contract->pointers[i]; const auto address=call->gp[p.argument]; guests[i]=address;
   if(address==0) { if(!p.nullable) { call->unsupported="simple pointer NULL refused"; return; } continue; }
   uint64_t size=p.extent==PointerExtent::Argument || p.extent==PointerExtent::CountedString ? Scalar(values,p.size_argument) : p.bytes;
   if(p.extent==PointerExtent::Argument && p.bytes!=0) { if(size>UINT64_MAX/p.bytes) { call->unsupported="simple pointer extent overflow refused"; return; } size*=p.bytes; }
   if(size==0 && !p.zero_length) { call->unsupported="simple pointer zero extent refused"; return; }
   const bool write=p.direction!=PointerDirection::Input;
   if(p.extent==PointerExtent::String || p.extent==PointerExtent::CountedString) {
    const auto limit=size<p.bytes ? size : p.bytes; bool terminated=false; uint64_t scanned=0;
    for(;scanned<limit;++scanned) { if(!call->pointer(address,scanned+1,false,&hosts[i])) { call->unsupported="simple string interval/protection refused"; return; } if(reinterpret_cast<const char*>(hosts[i])[scanned]==0) { ++scanned; terminated=true; break; } }
    if(!terminated && (p.extent==PointerExtent::String || size>p.bytes)) { call->unsupported="simple string termination/bound refused"; return; }
    size=scanned;
   }
   sizes[i]=size;
   if(!call->pointer(address,size==0 ? 1 : size,write && size!=0,&hosts[i]) || !Project(values,p.argument,hosts[i])) { call->unsupported="simple pointer interval/protection/alignment refused"; return; }
  }
  if(!contract->overlap && contract->count==2 && sizes[0]!=0 && sizes[1]!=0 && hosts[0]<hosts[1]+sizes[1] && hosts[1]<hosts[0]+sizes[0]) { call->unsupported="simple pointer overlap refused"; return; }
  auto* function=reinterpret_cast<R (*)(A...)>(fn);
  if constexpr(std::is_void_v<R>) std::apply(function,values);
  else {
   auto result=std::apply(function,values);
   if constexpr(std::is_pointer_v<R>) {
    const auto raw=reinterpret_cast<uint64_t>(result); uint64_t guest=0;
    if(raw==0 && !contract->return_nullable) { call->unsupported="simple pointer nonnull return refused"; return; }
    if(raw!=0) { bool valid=false; for(unsigned i=0;i<contract->count;++i) if(int(contract->pointers[i].argument)==contract->return_alias && raw>=hosts[i] && raw-hosts[i]<(sizes[i]==0 ? 1 : sizes[i])) { guest=guests[i]+raw-hosts[i]; valid=true; } if(!valid) { call->unsupported="simple pointer return alias refused"; return; } }
    call->rax=guest;
   } else SetSysvResult(call,result);
  }
  }
 }
};
template<typename R,typename... A,HleName Name> struct HleSimpleAdapter<R (*)(A...) noexcept,Name>: HleSimpleAdapter<R (*)(A...),Name> {};
template<HleName Name,typename F> HleAdapterFn HleRegisteredAdapter(F* /*function*/) {
 if constexpr(kSimplePointersEnabled && SimpleContractFor(Name)!=nullptr) return &HleSimpleAdapter<F*,Name>::Call;
 else return &HleAdapter<F*>::Call;
}
template<HleName Name,typename F> const HleSignature* HleRegisteredSignature(F* /*function*/) {
 static constexpr HleSignature signature=[] { auto value=HleSignatureTraits<F*>::value; if constexpr(kSimplePointersEnabled && SimpleContractFor(Name)!=nullptr) { static_assert(HleSimpleAdapter<F*,Name>::Matches(),"HLE_SIMPLE_CONTRACT_TYPE_MISMATCH"); value.adapter=&HleSimpleAdapter<F*,Name>::Call; value.pointers=SimpleContractFor(Name); } else value.adapter=&HleAdapter<F*>::Call; return value; }();
 return &signature;
}

} // namespace Loader

#endif /* KYTY_LOADER_HLE_ADAPTER_H_ */
