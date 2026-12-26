// SPDX-License-Identifier: GPL-2.0-only
#if defined(KYTY_FEX_GUEST)
const char* SysmoduleCall(const Import& import,SysvCall& call,LoaderAuthority* authority) {
 const auto id=uint16_t(call.gp[0]);
 if(import.dbg_name=="Sysmodule::SysmoduleLoadModule" && id==0x115) {
#if defined(KYTY_FEX_GUEST)
  if(!authority && LoaderObservationDisposable()) {
   try {
    if(!Libs::Sysmodule::RetainLoaderModule()) { Trace("STOP LOADER_INSTALL_FAILED reason=LOADER_REFERENCE_REFUSED resume=0"); _exit(77); }
   } catch(...) { _exit(77); }
   SetSysvResult(&call,0);
   return nullptr;
  }
  if(!authority || !authority->rendezvous) return "LOADER_LIVE_AUTHORITY_UNAVAILABLE";
  if(const auto* error=LoaderObservation(*authority)) return error;
  SetSysvResult(&call,0);
  return nullptr;
#else
  return "LOADER_LIVE_AUTHORITY_UNAVAILABLE";
#endif
 }
#if defined(KYTY_FEX_GUEST)
 const bool is_load=import.dbg_name=="Sysmodule::SysmoduleLoadModule";
 if(id!=6) {
  if(import.name!=(is_load ? "g8cM39EUZ6o[Sysmodule_v1][Sysmodule_v1.1][Func]" : "fMP5NHUOaMk[Sysmodule_v1][Sysmodule_v1.1][Func]")) return "BINDING_REFUSED";
  if(is_load && id==0xa4) {
   auto* symbols=Common::Singleton<RuntimeLinker>::Instance()->Symbols();
   // MsgDialog HLE is registered at startup; the native load only counts the reference and never initializes its UI state.
   for(const auto* required:{"lDqxaY1UbEo","b06Hh0DPEaE"}) {
    const SymbolResolve key{required,"MsgDialog.native","MsgDialog",SymbolType::Func,1,1,1};
    const auto* row=symbols ? symbols->Find(key) : nullptr;
    if(!row || !symbols->IsActive(*row) || !row->host || !row->vaddr || !row->hle_adapter || !row->hle_signature) return "MODULE_HLE_UNAVAILABLE";
   }
  }
  // LoadModule115 is intercepted above; the other ids reach the native reference table.
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&call);
  return nullptr;
 }
#endif
#if defined(KYTY_FEX_GUEST)
 const auto nid=import.dbg_name=="Sysmodule::SysmoduleLoadModule" ? "g8cM39EUZ6o[" : "fMP5NHUOaMk[";
 if(!import.name.starts_with(nid)) return "MODULE_NID";
 if(id!=6) return "MODULE_ID_UNQUALIFIED";
 auto* symbols=Common::Singleton<RuntimeLinker>::Instance()->Symbols();
 // Both principal exports witness the pinned Fiber v1 HLE registration, never guest exports.
 for(const auto* required:{"hVYD7Ou2pCQ","a0LLrZWac0M"}) {
  const SymbolResolve key{required,"Fiber","Fiber",SymbolType::Func,1,1,1};
  const auto* row=symbols ? symbols->Find(key) : nullptr;
  if(!row || !symbols->IsActive(*row) || !row->host || !row->vaddr || !row->hle_adapter || !row->hle_signature) return "MODULE_HLE_UNAVAILABLE";
 }
 SetSysvResult(&call,0);
 return nullptr;
#else
 return "MODULE_ID_UNQUALIFIED";
#endif
}
#endif
