// SPDX-License-Identifier: GPL-2.0-only
// Included inside GuestFixtures after Code; private to the one fixture selector.
struct AprFixtureIo {
 uint64_t destination=0,result=0,id=0;
 std::weak_ptr<const Libs::LibKernel::FileSystem::ReadOnlyFile> file;
 std::atomic<bool> first_copy{false},resume{false},timed_out{false},result_pinned{false},id_pinned{false};
 void* mount=nullptr;
 void (*retire_mount)(void*)=nullptr;
 std::atomic<unsigned> data_copies{0},result_copies{0},invalid_writes{0},owner_checks{0};
 std::atomic<uint64_t> copied{0};
 std::chrono::steady_clock::time_point deadline;
};
inline AprFixtureIo* apr_io=nullptr;
inline bool AprFixtureMap(uint64_t address,uint64_t size,bool write,uint64_t* host) {
 if (!host || !size || !Common::GuestMemory::Valid(address,size)) return false;
 const bool scratch=address>=memory && size<=0x20000 && address-memory<=0x20000-size;
 const bool data=apr_io && address>=apr_io->destination-4 && size<=0x10048 && address-(apr_io->destination-4)<=0x10048-size;
 if (!scratch && !data) return false;
 void* begin=nullptr; void* end=nullptr; int protection=0;
 if (VM::KernelQueryMemoryProtection(reinterpret_cast<void*>(address),&begin,&end,&protection)!=0 || !(protection&(write ? 2 : 1)) || address<reinterpret_cast<uint64_t>(begin) || address>reinterpret_cast<uint64_t>(end) || size>reinterpret_cast<uint64_t>(end)-address) return false;
 *host=Common::GuestMemory::HostAddress(address,size); return *host!=0;
}
inline bool AprWholeOperationVisible(const AprFixtureIo& state) {
 std::vector<std::pair<uint64_t,uint64_t>> ranges; std::vector<std::shared_ptr<const void>> owners; ranges.reserve(8); owners.reserve(8);
 return Libs::LibAmpr::Ampr::AprGuestWritesForCapture(ranges,owners) && !owners.empty() && std::find(ranges.begin(),ranges.end(),std::pair<uint64_t,uint64_t>{state.destination,0x10040})!=ranges.end() && std::find(ranges.begin(),ranges.end(),std::pair<uint64_t,uint64_t>{state.result,8})!=ranges.end();
}
inline bool AprFixtureWrite(uint64_t address,const void* source,uint64_t size) {
 auto& state=*apr_io; uint64_t host=0;
 if (!source || !AprFixtureMap(address,size,true,&host)) { ++state.invalid_writes; return false; }
 if (!AprWholeOperationVisible(state)) { ++state.invalid_writes; return false; } ++state.owner_checks;
 if (address==state.result) { state.result_pinned.store(!state.file.expired(),std::memory_order_release); ++state.result_copies; }
 const bool data=address>=state.destination && address<state.destination+0x10040;
 if (data && (size>0x10040 || address-state.destination>0x10040-size || state.file.expired())) { ++state.invalid_writes; return false; }
 const bool scratch=address>=memory && size<=0x20000 && address-memory<=0x20000-size;
 if (scratch) std::memcpy(reinterpret_cast<void*>(host),source,size);
 else if (!data || !VM::TryWriteBacking(address,source,size)) { ++state.invalid_writes; return false; }
 if (address==state.id) { state.retire_mount(state.mount); state.id_pinned.store(!state.file.expired(),std::memory_order_release); }
 if (data) {
  ++state.data_copies; state.copied.fetch_add(size,std::memory_order_relaxed);
  if (address==state.destination) {
   state.first_copy.store(true,std::memory_order_release);
   while (!state.resume.load(std::memory_order_acquire)) { if (std::chrono::steady_clock::now()>=state.deadline) { state.timed_out.store(true,std::memory_order_release); return false; } std::this_thread::yield(); }
  }
 }
 return true;
}
struct AprPrivateMount {
 std::filesystem::path sandbox,previous;
 bool mounted=false;
 AprPrivateMount() {
  namespace FS=Libs::LibKernel::FileSystem;
  const char* root=std::getenv("KYTY_FEX_FIXTURE_ROOT"); Check(root!=nullptr,"APR fixture requires KYTY_FEX_FIXTURE_ROOT"); const auto expected=std::filesystem::path(root); const auto cwd=std::filesystem::canonical(std::filesystem::current_path());
  Check(cwd==expected && std::filesystem::canonical(expected)==expected,"APR fixture requires the cwd named by KYTY_FEX_FIXTURE_ROOT"); previous=std::filesystem::canonical(FS::GetRealFilename("/download0"));
  Check(previous==cwd/"_DownloadData","APR saves only the frontend private cwd download0 mount");
  auto pattern=(cwd/"fixture-apr-private-XXXXXX").string(); std::vector<char> writable(pattern.begin(),pattern.end()); writable.push_back(0); const auto* created=::mkdtemp(writable.data()); Check(created,"APR creates private sandbox only during future fixture"); sandbox=created;
  Check(sandbox.parent_path()==cwd && std::filesystem::canonical(sandbox)==sandbox && std::filesystem::create_directory(sandbox/"root") && std::filesystem::create_directory(sandbox/"outside"),"APR sandbox and sibling escape witness remain private to N");
 }
 void Mount() { Libs::LibKernel::FileSystem::Mount(sandbox/"root","/download0"); mounted=true; }
 void Retire() { if (mounted) { Libs::LibKernel::FileSystem::Umount("/download0"); mounted=false; } }
 ~AprPrivateMount() {
  Retire(); Libs::LibKernel::FileSystem::Mount(previous,"/download0");
  std::error_code error; std::filesystem::remove_all(sandbox,error); Check(!error,"APR private sandbox cleanup");
 }
};
inline void AprRetainedFileContracts(RuntimeLinker* linker) {
 namespace APR=Libs::LibAmpr::Ampr;
 using Preparation=VM::GpuCodePreparation; using Phase=Preparation::Phase;
 const auto local_deadline=std::chrono::steady_clock::time_point{}+std::chrono::seconds(10),local_now=local_deadline-std::chrono::seconds(1);
 const std::array<const char*,5> sites{"preparation.deadline","preparation.cancelled","preparation.callbacks","preparation.begin_copy_phase","preparation.retired_phase"};
 for(size_t i=0;i<sites.size();++i) {
  Preparation preparation; preparation.deadline=local_deadline; preparation.phase=i<3 ? Phase::Submit : Phase::Selecting; preparation.tick=7;
  VM::GpuCodeRefusal record{}; auto* const initial=VM::g_gpu_code_refusal;
  {
   VM::GpuCodeRefusalScope scope(record); VM::GpuCodeRefusalInvocation invocation;
   if(i==1) preparation.Cancel();
   const auto result=i==0 ? preparation.Check(local_deadline) : i==1 ? preparation.Check(local_now) : i==2 ? preparation.Check(local_now,true) : i==3 ? preparation.BeginCopy(local_now) : preparation.Retired(local_now,true);
   Check(result==Status::CoherenceUnavailable && record.status==Status::CoherenceUnavailable && record.site && std::strcmp(record.site,sites[i])==0 && record.details[0]==uint64_t(i<3 ? Phase::Submit : Phase::Selecting) && record.details[1]==7 && preparation.deadline==local_deadline,"local coherence refusal records exact first site and pre-close phase/tick without deadline extension");
   Check(preparation.phase==(i==3 ? Phase::Selecting : Phase::Closed) && !preparation.copying.load(std::memory_order_acquire),"invalid BeginCopy unwinds copying; Check/Retired close only after snapshot");
   if(i<3) Check(record.details[2]==uint64_t((i==0 ? local_deadline : local_now).time_since_epoch().count()) && record.details[3]==uint64_t(local_deadline.time_since_epoch().count()),"local Check records its owned time and original deadline");
   const auto first=record;
   Check(VM::GpuCodeRefuse("fixture.later5","value",{9},nullptr,nullptr,Status::CoherenceUnavailable)==Status::CoherenceUnavailable && VM::GpuCodeRefuse("fixture.later4")==Status::UnsupportedDomain,"helper returns explicit5 and unchanged default4 independently of first-wins");
   Check(record.site==first.site && record.fields==first.fields && record.status==first.status && record.details==first.details,"status5 first-wins preserves exact site and scalar snapshot");
   { VM::GpuCodeRefusalInvocation unbound; Check(!VM::g_gpu_code_refusal,"status5 unbound reentry masks caller record"); VM::GpuCodeRefuse("fixture.masked5","none",{},nullptr,nullptr,Status::CoherenceUnavailable); }
   Check(VM::g_gpu_code_refusal==&record && record.site==first.site,"status5 unbound reentry restores first record");
   VM::GpuCodeRefusal inner{};
   { VM::GpuCodeRefusalScope nested(inner); VM::GpuCodeRefusalInvocation nested_invocation; Check(VM::GpuCodeRefuse("fixture.inner5","value",{7},nullptr,nullptr,Status::CoherenceUnavailable)==Status::CoherenceUnavailable && inner.status==Status::CoherenceUnavailable && inner.details[0]==7,"fresh nested status5 binding owns its record"); }
   Check(VM::g_gpu_code_refusal==&record && record.claimed && !inner.claimed && record.site==first.site,"nested status5 scope restores outer claim without overwrite");
  }
  Check(VM::g_gpu_code_refusal==initial && !record.claimed,"local status5 scopes restore initial TLS");
 }
 AprPrivateMount mount;
 const auto file_write=[](const std::filesystem::path& path,std::span<const uint8_t> bytes) { std::ofstream out(path,std::ios::binary|std::ios::out|std::ios::trunc); Check(bool(out),"APR fixture file open"); out.write(reinterpret_cast<const char*>(bytes.data()),std::streamsize(bytes.size())); out.close(); Check(bool(out),"APR fixture file exact write/close"); };
 std::vector<uint8_t> original(0x10020); for (size_t i=0;i<original.size();++i) original[i]=uint8_t((i*13u+7u)&255u); const std::array<uint8_t,8> escape{0x45,0x53,0x43,0x41,0x50,0x45,0,0};
 file_write(mount.sandbox/"root/original.bin",original); file_write(mount.sandbox/"outside/escape.bin",escape);
 std::filesystem::create_symlink(mount.sandbox/"outside/escape.bin",mount.sandbox/"root/final-link"); std::filesystem::create_directory_symlink(mount.sandbox/"outside",mount.sandbox/"root/intermediate-link"); mount.Mount();
 const auto list=memory+0x2400,path=memory+0x2800,ids=memory+0x2500,sizes=memory+0x2510,error_index=memory+0x2520,object=memory+0x3000,records=memory+0x3100,offset=memory+0x2600,result=memory+0x2700,submission=memory+0x2720;
 std::filesystem::create_directory(mount.sandbox/"root/dir");
 const std::array names{std::string(200,'a'),std::string(240,'b'),std::string(120,'c')};
 for(const auto& name:names) file_write(mount.sandbox/"root/dir"/name,{});
 const auto open_dir=Thunk(linker,"FileSystem::KernelOpen");
 const auto dir_path=[&](const char* name) { std::strcpy(Common::GuestMemory::Pointer<char>(path,std::strlen(name)+1),name); };
 dir_path("/download0/dir");
 const int dir_fd=int32_t(Returned(open_dir,{path,0x20000,0x16d}));
 Check(dir_fd>=3,"typed KernelOpen publishes a private directory descriptor");
 const auto fstat=Thunk(linker,"FileSystem::KernelFstat"),stat_out=path+0x180;
 using Libs::LibKernel::FileSystem::FileStat;
 auto* stat_bytes=Common::GuestMemory::Pointer<uint8_t>(stat_out-8,sizeof(FileStat)+16);
 const auto ai=Thunk(linker,"LibKernel::PthreadAttrInit"),ad=Thunk(linker,"LibKernel::PthreadAttrDestroy"),create=Thunk(linker,"LibKernel::PthreadCreate"),join=Thunk(linker,"LibKernel::PthreadJoin");
 const auto attr=path+0x280,token_cell=path+0x380,child_result=path+0x3c0;
 *Common::GuestMemory::Pointer<uint64_t>(child_result,8)=UINT64_MAX;
 // The child gives fstat its guest-stack address, then copies the result and both canaries out for inspection.
 Code child;
 child.B({0x48,0x81,0xec,0x88,0,0,0,0x48,0x89,0xe7,0xb9,0x88,0,0,0,0xb0,0xa5,0x88,0x07,0x48,0xff,0xc7,0xff,0xc9,0x75,0xf7});
 child.Mov(7,uint64_t(dir_fd)); child.B({0x48,0x8d,0x74,0x24,8}); child.Mov(0,fstat); child.B({0xff,0xd0});
 child.Mov(11,child_result); child.B({0x49,0x89,0x03,0x48,0x89,0xe6}); child.Mov(7,stat_out-8);
 child.B({0xb9,0x88,0,0,0,0x8a,0x06,0x88,0x07,0x48,0xff,0xc6,0x48,0xff,0xc7,0xff,0xc9,0x75,0xf2,0x48,0x81,0xc4,0x88,0,0,0,0x31,0xc0,0xc3});
 static_assert(sizeof(FileStat)+16==0x88);
 Check(Returned(ai,{attr})==0 && Returned(create,{token_cell,attr,child.Load("fixture-fstat-child-stack"),0})==0,"real FEX child writes FileStat on its own guest stack");
 const auto token=*Common::GuestMemory::Pointer<const uint64_t>(token_cell,8);
 Check(token && Returned(join,{token,0})==0 && Returned(ad,{attr})==0 && *Common::GuestMemory::Pointer<const uint64_t>(child_result,8)==0,"typed KernelFstat returns directory metadata from the child");
 const auto* stat=Common::GuestMemory::Pointer<const FileStat>(stat_out,sizeof(FileStat));
 const auto canary=[](uint8_t byte) { return byte==0xa5; };
 const auto* stat_end=stat_bytes+8+sizeof(FileStat);
 Check(stat->st_mode==0040777u && stat->st_size==1024 && stat->st_blksize==512 && stat->st_blocks==2 && std::all_of(stat_bytes,stat_bytes+8,canary) && std::all_of(stat_end,stat_end+8,canary),"KernelFstat describes packed directory bytes within the exact output extent");
 const auto getdents=Thunk(linker,"FileSystem::KernelGetdents"),close_dir=Thunk(linker,"FileSystem::KernelClose"),dir_out=memory+0x10008;
 const auto dir_block=uint64_t(stat->st_blksize);
 auto* dir_bytes=Common::GuestMemory::Pointer<uint8_t>(dir_out-8,dir_block+16);
 auto* entries=dir_bytes+8;
 std::memset(dir_bytes,0xa5,dir_block+16);
 Check(uint32_t(Returned(getdents,{uint64_t(dir_fd),dir_out,dir_block-1}))==uint32_t(Libs::LibKernel::KERNEL_ERROR_EINVAL) && std::all_of(dir_bytes,dir_bytes+dir_block+16,canary),"short directory count leaves destination and cursor untouched");
 const auto rejected=Invoke(getdents,{uint64_t(dir_fd),Common::GuestMemory::Domain,dir_block});
 Check(!rejected.returned && rejected.reason=="KERNEL_DIRECTORY_OUTPUT","directory copy rejects a destination outside the guest domain");
 std::array<unsigned,names.size()> seen{};
 for(int block=0;block<2;++block) {
  Check(Returned(getdents,{uint64_t(dir_fd),dir_out,dir_block})==dir_block && std::all_of(dir_bytes,entries,canary) && std::all_of(entries+dir_block,entries+dir_block+8,canary),"KernelGetdents copies one block and preserves both guards");
  for(uint64_t cursor=0;cursor<dir_block;) {
   Check(dir_block-cursor>=12,"whole directory entry header");
   const auto* entry=entries+cursor;
   uint16_t length=0; std::memcpy(&length,entry+4,sizeof(length));
   Check(length>=uint32_t(9+entry[7]) && length%4==0 && length<=dir_block-cursor && entry[8+entry[7]]==0,"directory record length and NUL are inside the block");
   const auto name=std::string_view(reinterpret_cast<const char*>(entry+8),entry[7]);
   for(size_t i=0;i<names.size();++i) if(name==names[i]) {
    Check(entry[6]==8,"directory regular-file entry type");
    ++seen[i];
   }
   cursor+=length;
  }
 }
 Check(std::all_of(seen.begin(),seen.end(),[](unsigned count) { return count==1; }),"each fixture file appears exactly once across directory reads");
 std::memset(dir_bytes,0xa5,dir_block+16);
 Check(Returned(getdents,{uint64_t(dir_fd),dir_out,dir_block})==0 && std::all_of(dir_bytes,dir_bytes+dir_block+16,canary),"directory EOF leaves the destination untouched");
 Check(Returned(close_dir,{uint64_t(dir_fd)})==0 && uint32_t(Returned(close_dir,{uint64_t(dir_fd)}))==uint32_t(Libs::LibKernel::KERNEL_ERROR_EBADF),"typed KernelClose retires only once");
 Oracle("KERNEL_GETDENTS_DIRECTORY_PASS");
 std::memset(stat_bytes,0xa5,sizeof(FileStat)+16);
 Check(uint32_t(Returned(fstat,{uint64_t(dir_fd),stat_out}))==uint32_t(Libs::LibKernel::KERNEL_ERROR_EBADF) && std::all_of(stat_bytes,stat_bytes+sizeof(FileStat)+16,canary),"retired KernelFstat descriptor preserves output");
 Oracle("KERNEL_FSTAT_DIRECTORY_PASS");
 dir_path("/download0/original.bin");
 Check(uint32_t(Returned(open_dir,{path,0x20000,0x16d}))==uint32_t(Libs::LibKernel::KERNEL_ERROR_ENOTDIR),"KernelOpen returns ENOTDIR for a regular leaf");
 dir_path("/download0/original.bin/dir");
 Check(uint32_t(Returned(open_dir,{path,0x20000,0x16d}))==uint32_t(Libs::LibKernel::KERNEL_ERROR_ENOENT),"KernelOpen returns ENOENT for a regular intermediate component");
 dir_path("/download0/intermediate-link");
 const auto refused_dir=Invoke(open_dir,{path,0x20000,0x16d});
 Check(!refused_dir.returned && (refused_dir.reason=="OPEN_SYMLINK" || refused_dir.reason=="OPEN_ESCAPE"),"KernelOpen refuses symlink directories before descriptor publication");
 Oracle("KERNEL_OPEN_DIRECTORY_PASS");
 const auto resolve=[&](const char* name) { const uint32_t id_before=0xfeedface; const uint64_t size_before=0xfeedfacefeedfaceull; std::memcpy(Common::GuestMemory::Pointer<void>(path,std::strlen(name)+1),name,std::strlen(name)+1); std::memcpy(Common::GuestMemory::Pointer<void>(list,8),&path,8); std::memcpy(Common::GuestMemory::Pointer<void>(ids,4),&id_before,4); std::memcpy(Common::GuestMemory::Pointer<void>(error_index,4),&id_before,4); std::memcpy(Common::GuestMemory::Pointer<void>(sizes,8),&size_before,8); Check(std::strcmp(Common::GuestMemory::Pointer<const char>(path,std::strlen(name)+1),name)==0 && *Common::GuestMemory::Pointer<const uint64_t>(list,8)==path && *Common::GuestMemory::Pointer<const uint32_t>(ids,4)==id_before && *Common::GuestMemory::Pointer<const uint32_t>(error_index,4)==id_before && *Common::GuestMemory::Pointer<const uint64_t>(sizes,8)==size_before,"APR resolver sentinels"); int status=0x1234; const auto* reason=Libs::AprShared::ResolvePathsToIdsAndSizesGuest(list,1,ids,sizes,error_index,AprFixtureMap,&status); return std::pair{reason,status}; };
 for (const auto* name:{"/download0/final-link","/download0/intermediate-link/escape.bin"}) {
  const auto [reason,status]=resolve(name); const auto id=*Common::GuestMemory::Pointer<const uint32_t>(ids,4),error=*Common::GuestMemory::Pointer<const uint32_t>(error_index,4); const auto size=*Common::GuestMemory::Pointer<const uint64_t>(sizes,8);
  Check(reason && (std::string_view(reason)=="OPEN_SYMLINK" || std::string_view(reason)=="OPEN_ESCAPE") && status==0 && id==0xfeedface && size==0xfeedfacefeedfaceull && error==0xfeedface,"real resolver rejects final/intermediate escape before any guest output publication");
 }
 const auto [reason,status]=resolve("/download0/original.bin"); const auto id=*Common::GuestMemory::Pointer<const uint32_t>(ids,4); const auto size=*Common::GuestMemory::Pointer<const uint64_t>(sizes,8); Check(!reason && status==0 && (id&0x80000000u) && id!=UINT32_MAX && size==original.size(),"real guest resolve returns confined ID and pinned fstat size");
 AprFixtureIo io; io.result=result; io.id=submission; io.mount=&mount; io.retire_mount=+[](void* owner) { static_cast<AprPrivateMount*>(owner)->Retire(); }; io.file=Libs::AprShared::AprFileForTest(id); Check(!io.file.expired(),"APR resolver owns real retained file/root");
 std::filesystem::rename(mount.sandbox/"root/original.bin",mount.sandbox/"root/pinned.bin"); std::filesystem::create_symlink(mount.sandbox/"outside/escape.bin",mount.sandbox/"root/original.bin");
 int64_t physical=0; Check(VM::KernelAllocateDirectMemory(0,0x200000000,0x14000,0x4000,3,&physical)==0,"APR destination allocation"); void* view=nullptr; void* alias=nullptr;
 Check(VM::KernelMapDirectMemory(&view,0x14000,0xf2,0,physical,0x4000)==0 && VM::KernelMapDirectMemory(&alias,0x14000,0xf2,0,physical,0x4000)==0,"APR destination and capture physical alias"); io.destination=reinterpret_cast<uint64_t>(view)+0x100; apr_io=&io;
 std::vector<uint8_t> before(0x10048,0xa5); Check(VM::TryWriteBacking(io.destination-4,before.data(),before.size()),"APR complete destination/tail canaries");
 const auto invoke_adapter=[&](const char* name) { const auto& row=Symbol(linker,name); SysvCall call{}; call.gp[0]=Common::GuestMemory::HostAddress(object,40); reinterpret_cast<HleAdapterFn>(row.hle_adapter)(row.vaddr,&call); Check(!call.unsupported && call.rax==0,"real APR command lifecycle adapter"); };
 invoke_adapter("Ampr::CommandBufferConstructor"); Check(Returned(Thunk(linker,"Ampr::AprCommandBufferConstructor"),{object,0,0})==0 && Returned(Thunk(linker,"Ampr::CommandBufferSetBuffer"),{object,records,0x100})==0,"actual APR constructors and SetBuffer"); const uint64_t zero=0; std::memcpy(Common::GuestMemory::Pointer<void>(offset,8),&zero,8); Check(*Common::GuestMemory::Pointer<const uint64_t>(offset,8)==zero,"APR explicit file offset"); int appended=-1;
 std::array<uint64_t,8> lookup_snapshot; lookup_snapshot.fill(UINT64_MAX);
 Check(!APR::AprCommandBufferReadFileGuest(object,id,io.destination,0x10040,offset,AprFixtureMap,&appended,&lookup_snapshot) && appended==0 && lookup_snapshot==std::array<uint64_t,8>{},"real guest read captures resolved ID and clears unused lookup snapshot");
 io.deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2); int queued=-1;
 Check(!APR::AprSubmitCommandBufferAndGetResultGuest(object,0,result,submission,AprFixtureMap,AprFixtureWrite,&queued) && queued==0,"real async submission pins file/root and whole destination before ID publication"); const auto ticket=*Common::GuestMemory::Pointer<const uint32_t>(submission,4); Check(ticket,"actual submission ID");
 while (!io.first_copy.load(std::memory_order_acquire) && std::chrono::steady_clock::now()<io.deadline) std::this_thread::yield();
 Check(io.first_copy.load(std::memory_order_acquire) && io.data_copies==1 && io.copied==0x10000 && !io.file.expired(),"real first read chunk reached bounded barrier with retained descriptor");
 Check(io.id_pinned && !mount.mounted && Libs::AprShared::AprFileForTest(id).expired() && !io.file.expired(),"ID publication callback unmount retired registry IDs while queued operation still pins original file/root");
 uint64_t generation=0; Check(VM::TryGpuCodeVmGeneration(generation)==Status::Ready,"APR capture generation"); VM::GpuCodeScratch scratch; Check(scratch.Prepare()==Status::Ready,"APR scratch prepared before authority"); VM::GpuCodeIdentity identity; std::vector<uint32_t> payload(4,0xfeedface); auto captured=Status::InvalidRange;
 std::thread cp([&] { GpuCodeAuthority authority; captured=authority.TryAcquire(io.deadline); if (captured==Status::Ready) captured=VM::CaptureDirectGpuCode(authority,reinterpret_cast<uint64_t>(alias)+0x100,payload,generation,identity,scratch); }); cp.join();
 Check(captured==Status::UnsupportedDomain && !identity.direct && payload==std::vector<uint32_t>(4,0xfeedface),"actual in-flight APR operation excludes physical-alias capture between real chunks");
 io.resume.store(true,std::memory_order_release); int complete=1;
 while (complete==1 && std::chrono::steady_clock::now()<io.deadline) complete=APR::AprWaitCommandBufferSlice(ticket);
 Check(complete==0 && !io.timed_out && !io.invalid_writes && io.data_copies==2 && io.copied==original.size() && io.result_copies==1 && io.owner_checks==4 && io.result_pinned && io.file.expired(),"real async result completes with exact bytes; file/root released only after final publication");
 std::array<int32_t,2> result_words{-1,-1}; std::vector<uint8_t> actual(before.size()); std::memcpy(result_words.data(),Common::GuestMemory::Pointer<const void>(result,sizeof(result_words)),sizeof(result_words)); Check(result_words==std::array<int32_t,2>{0,0} && VM::TryReadBacking(io.destination-4,actual.data(),actual.size()) && std::all_of(actual.begin(),actual.begin()+4,[](auto byte){return byte==0xa5;}) && std::equal(original.begin(),original.end(),actual.begin()+4) && std::all_of(actual.begin()+4+original.size(),actual.end(),[](auto byte){return byte==0xa5;}),"replacement pathname never reopened: original bytes only, EOF tail and both canaries untouched");
 std::array<uint8_t,0x140> command_before{},command_after{}; std::memcpy(command_before.data(),Common::GuestMemory::Pointer<const void>(object,command_before.size()),command_before.size()); Check(std::memcmp(Common::GuestMemory::Pointer<const void>(object,command_before.size()),command_before.data(),command_before.size())==0,"stale-ID command preimage");
 appended=0x1234; lookup_snapshot.fill(UINT64_MAX);
 const auto* stale=APR::AprCommandBufferReadFileGuest(object,id,io.destination,4,offset,AprFixtureMap,&appended,&lookup_snapshot); std::memcpy(command_after.data(),Common::GuestMemory::Pointer<const void>(object,command_after.size()),command_after.size()); Check(stale && std::string_view(stale)=="APR_READ_FILE_ID" && appended==0x1234 && command_after==command_before && lookup_snapshot[0]==1 && lookup_snapshot[1]>id && lookup_snapshot[1]<=UINT32_MAX && lookup_snapshot[4]==0 && lookup_snapshot[5]==0 && lookup_snapshot[6]==0 && lookup_snapshot[7]==0,"retired guest ID snapshots missing registry entry without command/result mutation");
 const auto retired_snapshot=lookup_snapshot; lookup_snapshot.fill(UINT64_MAX);
 const auto* unknown=APR::AprCommandBufferReadFileGuest(object,UINT32_MAX,io.destination,4,offset,AprFixtureMap,&appended,&lookup_snapshot); std::memcpy(command_after.data(),Common::GuestMemory::Pointer<const void>(object,command_after.size()),command_after.size()); Check(unknown && std::string_view(unknown)=="APR_READ_FILE_ID" && appended==0x1234 && command_after==command_before && lookup_snapshot==retired_snapshot,"never-issued sentinel refuses with fresh lookup snapshot and unchanged command/result");
 lookup_snapshot.fill(UINT64_MAX);
 const auto* bad_stack=APR::AprCommandBufferReadFileGuest(object,id,io.destination,4,0,AprFixtureMap,&appended,&lookup_snapshot); std::memcpy(command_after.data(),Common::GuestMemory::Pointer<const void>(object,command_after.size()),command_after.size()); Check(bad_stack && std::string_view(bad_stack)=="APR_READ_FILE_STACK" && appended==0x1234 && command_after==command_before && lookup_snapshot==std::array<uint64_t,8>{},"pre-lookup refusal clears snapshot without borrowing previous observation");
 Check(VM::TryGpuCodeVmGeneration(generation)==Status::Ready,"APR postcompletion generation");
 const auto wrong_generation=generation==UINT64_MAX ? generation-1 : generation+1;
 const auto payload_before=payload; const auto identity_before=identity;
 const auto same_identity=[](const auto& left,const auto& right) {
  if(left.domain!=right.domain || left.vm_generation!=right.vm_generation || left.storage_address!=right.storage_address || left.storage_size!=right.storage_size || left.direct.has_value()!=right.direct.has_value()) return false;
  if(!left.direct) return true;
  const auto& a=*left.direct;const auto& b=*right.direct;
  return a.physical==b.physical && a.storage_physical==b.storage_physical && a.backing==b.backing && !a.backing.owner_before(b.backing) && !b.backing.owner_before(a.backing) && a.mappings==b.mappings && a.allocations==b.allocations;
 };
 std::thread after([&] {
  auto* const initial=VM::g_gpu_code_refusal; Check(!initial,"APR postcompletion CP starts with no diagnostic binding");
  VM::GpuCodeRefusal refused{},fresh{}; const auto capture_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(1);
  {
   VM::GpuCodeRefusalScope scope(refused); VM::GpuCodeRefusalInvocation invocation;
   GpuCodeAuthority authority; captured=authority.TryAcquire(capture_deadline); Check(captured==Status::Ready && authority.Held(),"APR wrong-generation capture uses real Held authority");
   captured=VM::CaptureDirectGpuCode(authority,reinterpret_cast<uint64_t>(alias)+0x100,payload,wrong_generation,identity,scratch);
  }
  Check(VM::g_gpu_code_refusal==initial && !refused.claimed && captured==Status::CoherenceUnavailable && refused.status==Status::CoherenceUnavailable && refused.site && std::strcmp(refused.site,"capture.generation_changed")==0 && refused.selected_generation_present && refused.current_generation_present && refused.selected_generation==wrong_generation && refused.current_generation==generation && refused.details[0]==wrong_generation && refused.details[1]==generation && payload==payload_before && same_identity(identity,identity_before),"real generation5 preserves payload and every identity field/owner; same CP restores TLS after authority unwind");
  const auto refusal_before=refused;
  {
   VM::GpuCodeRefusalScope scope(fresh); VM::GpuCodeRefusalInvocation invocation;
   GpuCodeAuthority authority; captured=authority.TryAcquire(capture_deadline); Check(captured==Status::Ready && authority.Held(),"APR fresh same-CP capture reacquires real authority");
   captured=VM::CaptureDirectGpuCode(authority,reinterpret_cast<uint64_t>(alias)+0x100,payload,generation,identity,scratch);
  }
  Check(VM::g_gpu_code_refusal==initial && !fresh.claimed && !fresh.site && !fresh.fields && fresh.status==Status::Ready && refused.site==refusal_before.site && refused.fields==refusal_before.fields && refused.status==refusal_before.status && refused.details==refusal_before.details && refused.selected_generation==refusal_before.selected_generation && refused.current_generation==refusal_before.current_generation,"fresh same-CP success keeps refusal record empty and previous generation5 immutable");
 }); after.join();
 Check(captured==Status::Ready && identity.direct && identity.direct->backing && std::memcmp(payload.data(),original.data(),16)==0,"whole-operation writer exclusion releases after actual result completion"); identity={};
 Check(Returned(Thunk(linker,"Ampr::CommandBufferReset"),{object})==0,"APR command metadata reset after completed operation"); invoke_adapter("Ampr::CommandBufferDestructor"); apr_io=nullptr;
 Check(VM::KernelMunmap(reinterpret_cast<uint64_t>(view),0x14000)==0 && VM::KernelMunmap(reinterpret_cast<uint64_t>(alias),0x14000)==0 && VM::KernelCheckedReleaseDirectMemory(physical,0x14000)==0,"APR destination aliases and owners released");
 std::printf("APR_RETAINED_FILE_CASE scope=real_guest_resolve_ID_async_read_result confinement=final_and_intermediate_symlink replacement=pinned_original whole_operation=actual_two_chunks GPU=NOT_RUN\n");
}
