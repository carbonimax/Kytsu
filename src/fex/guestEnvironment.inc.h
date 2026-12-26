// SPDX-License-Identifier: GPL-2.0-only
// Included inside FexGuest's private namespace; native state retains guest bits only.
#if defined(KYTY_FEX_GUEST)
struct EnvironmentView { int32_t argc=0; uint64_t argv=0,envp=0; std::vector<std::string> strings; };
uint64_t environment_params=0;
int32_t environment_argc=0;
const char* EnvironmentString(uint64_t address, std::string* text) {
 text->clear();
 for(uint64_t i=0;i<4096;++i) {
  uint64_t host=0;
  if(!Common::GuestMemory::Valid(address,i+1) || !HlePointer(address+i,1,false,&host)) return "ENV_STRING";
  const char c=*reinterpret_cast<const char*>(host);
  if(c==0) return nullptr;
  text->push_back(c);
 }
 return "ENV_STRING";
}
const char* ReadEnvironment(uint64_t address, EnvironmentView* view) {
 if(address==0) return nullptr;
 uint64_t host=0;
 if((address&7)!=0 || !HlePointer(address,8,false,&host)) return "ENV_STRUCTURE";
 std::memcpy(&view->argc,reinterpret_cast<const void*>(host),4);
 if(view->argc<0 || view->argc>4096) return "ENV_ARGC";
 const uint64_t argv_bytes=8*(uint64_t(view->argc)+2);
 if(!HlePointer(address,8+argv_bytes,false,&host)) return "ENV_STRUCTURE";
 try { view->strings.resize(view->argc); } catch(const std::bad_alloc&) { return "ENV_ALLOCATION"; }
 view->argv=address+8; view->envp=view->argv+8*(view->argc+1);
 for(int32_t i=0;i<=view->argc;++i) {
  uint64_t string=0;
  std::memcpy(&string,reinterpret_cast<const void*>(host+8+8*i),8);
  if(i==view->argc) { if(string!=0) return "ENV_ARGV_SENTINEL"; }
  else { if(string==0) return "ENV_ARGV_NULL"; if(const auto* error=EnvironmentString(string,&view->strings[i])) return error; }
 }
 std::string text;
 for(unsigned i=0;i<=64;++i) {
  uint64_t cell=0,string=0;
  if(!HlePointer(view->envp+8*i,8,false,&cell)) return "ENV_ENVP_EXTENT";
  std::memcpy(&string,reinterpret_cast<const void*>(cell),8);
  if(string==0) return nullptr;
  if(i==64) return "ENV_ENVP_SENTINEL";
  if(const auto* error=EnvironmentString(string,&text)) return error;
 }
 return "ENV_ENVP_SENTINEL";
}
// Lifecycle writes belong to the main thread, before any guest children; reads revalidate retained memory.
bool EnvironmentCall(const Import& import, SysvCall& call, const char** error) {
 const auto& name=import.dbg_name;
 if(name!="LibC::init_env" && name!="LibKernel::getargc" && name!="LibKernel::getargv") return false;
 const bool init=name=="LibC::init_env";
 if(init) {
#if defined(KYTY_FEX_GUEST)
  if(g->child || live_children.load()!=0) { *error="ENV_LIFECYCLE_FROZEN"; return true; }
#endif
 }
 EnvironmentView view;
 *error=ReadEnvironment(init ? call.gp[0] : environment_params,&view);
 if(*error!=nullptr) return true;
 if(!init && view.argc!=environment_argc) { *error="ENV_RETAINED_CHANGED"; return true; }
 if(init) {
  for(int i=0;i<view.argc;++i) Trace("ENV_ARGV index=%d text=%s",i,view.strings[i].c_str());
  Libs::LibC::SetGuestEnvironment(view.argc,view.argv,view.envp);
  environment_params=call.gp[0]; environment_argc=view.argc; call.rax=0;
 } else {
  HleAdapterCall(import,&call);
  const auto expected=(name=="LibKernel::getargc") ? uint64_t(view.argc) : view.argv;
  if(call.unsupported!=nullptr || call.rax!=expected) *error="ENV_NATIVE_STATE";
 }
 return true;
}
#endif
