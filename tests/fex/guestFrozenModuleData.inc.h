// SPDX-License-Identifier: GPL-2.0-only
// Adapted from the existing candidate-fixture-module-data.inc: the same owned ELF vector/struct/memcpy data, without init or relocation.
inline std::vector<uint8_t> FrozenModuleFixtureImage() {
 static_assert(sizeof(Elf64_Ehdr)==64 && sizeof(Elf64_Phdr)==56 && sizeof(Elf64_Dyn)==16 && sizeof(Elf64_Sym)==24);
 const uint16_t endian=1; Check(*reinterpret_cast<const uint8_t*>(&endian)==1,"frozen fixture little endian");
 std::vector<uint8_t> image(0x9200,0);
 const auto put=[&](size_t offset,const auto& value) { Check(offset<=image.size() && sizeof(value)<=image.size()-offset,"frozen serialized write bounds"); std::memcpy(image.data()+offset,&value,sizeof(value)); };
 Elf64_Ehdr header{}; constexpr uint8_t ident[16]={0x7f,'E','L','F',2,1,1,9,2,0,0,0,0,0,0,0};
 std::memcpy(header.e_ident,ident,sizeof(ident)); header.e_type=ET_DYNAMIC; header.e_machine=EM_X86_64; header.e_version=EV_CURRENT; header.e_phoff=64; header.e_ehsize=64; header.e_phentsize=56; header.e_phnum=6; header.e_shoff=0x200; header.e_shentsize=sizeof(Elf64_Shdr); header.e_shnum=2; put(0,header);
 Elf64_Shdr bss{}; bss.sh_type=SHT_NOBITS; bss.sh_flags=3; bss.sh_addr=0x4800; bss.sh_offset=image.size(); bss.sh_size=0x3800; bss.sh_addralign=8; put(0x200+sizeof(Elf64_Shdr),bss);
 constexpr std::array<Elf64_Phdr,6> phdr{{
  {PT_LOAD,PF_R|PF_X,0x4000,0,0,0x300,0x4000,0x4000},
  {PT_LOAD,PF_R|PF_W,0x8000,0x4000,0x4000,0x800,0x880,0x4000},
  {PT_DYNAMIC,PF_R|PF_W,0x8200,0x4200,0x4200,0x140,0x140,8},
  {PT_OS_DYNLIBDATA,PF_R,0x9000,0,0,0x200,0x200,1},
  {PT_TLS,PF_R,0,0,0,0,0,0},
  {PT_LOAD,0,0x8880,0x4880,0x4880,0x80,0x80,0x4000}
 }}; put(64,phdr);
 constexpr std::array<Elf64_Dyn,20> dynamic{{
  {DT_STRTAB,{0x4400}}, {DT_STRSZ,{122}}, {DT_OS_SYMTAB,{1}}, {DT_SYMENT,{24}}, {DT_OS_SYMTABSZ,{216}},
  {DT_PLTREL,{DT_RELA}}, {DT_OS_JMPREL,{0x180}}, {DT_PLTRELSZ,{0}}, {DT_OS_RELA,{0x180}}, {DT_RELASZ,{0}}, {DT_RELAENT,{24}},
  {DT_OS_NEEDED_MODULE,{0x000001020000006aull}}, {DT_OS_NEEDED_MODULE,{0x000008080000005full}},
  {DT_OS_MODULE_INFO,{0x000009090000005full}}, {DT_OS_MODULE_INFO,{0x0001020300000071ull}},
  {DT_OS_IMPORT_LIB,{0x000000030000004eull}}, {DT_OS_IMPORT_LIB,{0x000000090000005full}},
  {DT_OS_EXPORT_LIB,{0x000000090000005full}}, {DT_OS_EXPORT_LIB,{0x0001000400000057ull}}, {DT_NULL,{0}}
 }}; put(0x8200,dynamic);
 constexpr char strings[]="\0frozen-f#A#A\0frozen-f#B#B\0frozen-o#A#A\0frozen-n#A#A\0filtered#A#A\0not-triplet\0libAlpha\0libBeta\0libIgnored\0libMod\0libOther";
 static_assert(sizeof(strings)==122); put(0x8400,strings);
 // Deliberately unaligned OS symtab: production must copy into constructed objects before typed reads.
 constexpr std::array<Elf64_Sym,9> symbols{{{},
  {1,uint8_t((STB_GLOBAL<<4)|STT_FUNC),0,0,0x100,1}, {14,uint8_t((STB_WEAK<<4)|STT_FUNC),0,0,0x110,1},
  {1,uint8_t((STB_WEAK<<4)|STT_FUNC),0,0,0x120,1}, {27,uint8_t((STB_GLOBAL<<4)|STT_OBJECT),0,0,0x4010,8},
  {40,uint8_t((STB_WEAK<<4)|STT_NOTYPE),0,0,0x4020,8}, {53,uint8_t(STT_FUNC),0,0,0x130,1},
  {53,uint8_t((STB_GLOBAL<<4)|STT_FUNC),0,0,0,0}, {66,uint8_t((STB_GLOBAL<<4)|STT_FUNC),0,0,0x140,1}
 }}; put(0x9001,symbols);
 std::fill(image.begin()+0x8880,image.begin()+0x8900,0xa5);
 image[0x4100]=0xc3; image[0x4110]=0x90; image[0x4120]=0xc3;
 constexpr uint64_t data=0x1122334455667788ull; put(0x8010,data);
 return image;
}

inline void LoaderOldDataObservationSetup(RuntimeLinker* linker,const std::filesystem::path& app0) {
 auto old=FrozenModuleFixtureImage();
 const auto put=[&](auto& image,size_t offset,const auto& value) { Check(offset<=image.size() && sizeof(value)<=image.size()-offset,"owned old-data image serialization bounds"); std::memcpy(image.data()+offset,&value,sizeof(value)); };
 constexpr char nid[]="H7OgYdLtOB4#A#A";
 std::memcpy(old.data()+0x8400+122,nid,sizeof(nid));
 const Elf64_Dyn strings{DT_STRSZ,{122+sizeof(nid)}},relasz{DT_RELASZ,{sizeof(Elf64_Rela)}};
 put(old,0x8200+sizeof(Elf64_Dyn),strings); put(old,0x8200+9*sizeof(Elf64_Dyn),relasz);
 const Elf64_Sym import{122,uint8_t((STB_GLOBAL<<4)|STT_FUNC),0,0,0,0}; put(old,0x9001+7*sizeof(Elf64_Sym),import);
 const Elf64_Rela relocation{0x4010,(uint64_t{7}<<32)|R_X86_64_GLOB_DAT,0}; put(old,0x9180,relocation);
 auto candidate=old;
 const Elf64_Dyn no_relas{DT_RELASZ,{0}},module{DT_OS_MODULE_INFO,{0x000001020000006aull}},library{DT_OS_EXPORT_LIB,{0x000000030000004eull}};
 put(candidate,0x8200+9*sizeof(Elf64_Dyn),no_relas); put(candidate,0x8200+14*sizeof(Elf64_Dyn),module); put(candidate,0x8200+17*sizeof(Elf64_Dyn),library);
 auto exported=import; exported.st_value=0x100; exported.st_size=1; put(candidate,0x9001+7*sizeof(Elf64_Sym),exported);
 const auto directory=app0/"frozen-elf-r2",old_path=directory/"old-data.prx",candidate_directory=app0/"sce_module";
 Check(std::filesystem::create_directory(candidate_directory),"new private old-data candidate directory");
 const auto write=[&](const auto& path,const auto& image) { auto* file=std::fopen(path.string().c_str(),"wbx"); Check(file,"new synthetic old-data file only"); const auto count=std::fwrite(image.data(),1,image.size(),file); const auto closed=std::fclose(file); Check(count==image.size() && closed==0,"complete synthetic old-data file write"); };
 // Exercise the retained buffer, not the larger preceding DYNLIBDATA segment.
 auto duplicate=FrozenModuleFixtureImage(); const Elf64_Phdr smaller{PT_OS_DYNLIBDATA,PF_R,0x9000,0,0,0x100,0x100,1}; put(duplicate,64+4*sizeof(Elf64_Phdr),smaller);
 const auto duplicate_path=directory/"duplicate-dynlibdata.prx"; write(duplicate_path,duplicate);
 { Elf64 parsed; parsed.Open(duplicate_path); Check(parsed.GetDynamicData(0x80,0x80) && !parsed.GetDynamicData(0x80,0x100),"normal ELF copy bound uses last retained DYNLIBDATA allocation"); }
 write(old_path,old); write(candidate_directory/"libSceNpCppWebApi.prx",candidate);
 auto* program=linker->LoadProgram(old_path); Check(program && program->dynamic_info && program->dynamic_info->rela_table_total_size==sizeof(Elf64_Rela) && program->rela_bits.size()==1 && !program->rela_bits[0],"ordinary loader captures the old-data record without consuming frozen relocations");
 old_data_program=program->unique_id; old_data_destination=program->base_vaddr+0x4010;
 Check(Libs::LibKernel::FileSystem::GetRealFilename("/app0/sce_module/libSceNpCppWebApi.prx")==candidate_directory/"libSceNpCppWebApi.prx","pure table115 path resolves to newly owned private synthetic candidate");
}

inline void FrozenModuleRecords(const SymbolDatabase& symbols,uint64_t base) {
 constexpr std::array<const char*,5> names{{"frozen-f[libAlpha_v3][libMod_v1.2][Func]","frozen-f[libBeta_v4][libOther_v2.3][Func]","frozen-f[libAlpha_v3][libMod_v1.2][Func]","frozen-o[libAlpha_v3][libMod_v1.2][Object]","frozen-n[libAlpha_v3][libMod_v1.2][NoType]"}};
 constexpr std::array<uint64_t,5> values{{0x100,0x110,0x120,0x4010,0x4020}};
 const auto& records=symbols.Records(); Check(records.size()==5,"frozen independent export count and filters");
 for(size_t i=0;i<names.size();++i) { const auto& r=records[i]; Check(r.versioned_name==names[i] && r.vaddr==base+values[i] && r.dbg_name.empty() && !r.host && r.nid.empty() && r.library.empty() && r.module.empty() && !r.library_version && !r.module_version_major && !r.module_version_minor && !r.hle_signature && !r.hle_object_type && !r.hle_adapter,"frozen complete ordered record oracle"); }
 const SymbolResolve exact{"frozen-f","libAlpha","libMod",SymbolType::Func,3,1,2};
 Check(symbols.Find(exact)==&records[2] && symbols.FindByNid("frozen-f",SymbolType::Func)==&records[0] && symbols.FindByNid("frozen-o",SymbolType::Object)==&records[3] && symbols.FindByNid("frozen-n",SymbolType::NoType)==&records[4],"frozen last exact / first cross-library fallback / three types");
 Check(symbols.FindByNid("filtered",SymbolType::Func)==nullptr,"frozen local and zero-valued symbols excluded from exports");
}

inline void FrozenModuleContracts(RuntimeLinker* linker,const std::filesystem::path& app0) {
 Check(app0.is_absolute() && app0.filename()=="private-app0" && std::filesystem::canonical(app0)==app0,"frozen fixture uses existing canonical private app0");
 const auto directory=app0/"frozen-elf-r2"; Check(std::filesystem::create_directory(directory),"frozen fixture new private directory, no overwrite of earlier evidence");
 const auto path=directory/"module.prx"; const auto a=FrozenModuleFixtureImage(); auto b=a; b[0x4100]=0xb2; b[0x8010]=0xb2; b[0x8880]=0xb2; const uint32_t bad_name=UINT32_MAX; std::memcpy(b.data()+0x9019,&bad_name,4);
 const auto write=[&](const std::vector<uint8_t>& bytes,const char* mode) { auto* file=std::fopen(path.string().c_str(),mode); Check(file,"frozen private file open"); const auto written=std::fwrite(bytes.data(),1,bytes.size(),file); const auto closed=std::fclose(file); Check(written==bytes.size() && closed==0,"frozen full write and close"); };
 auto* archive=std::fopen((directory/"captured-A.elf").string().c_str(),"wbx"); Check(archive,"frozen A evidence new file"); const auto archived=std::fwrite(a.data(),1,a.size(),archive); const auto archive_closed=std::fclose(archive); Check(archived==a.size() && archive_closed==0,"frozen A evidence exact write and close");
 write(a,"wbx"); const char* error=nullptr; const auto before_prepare=linker->FrozenEffectsForTest(); auto prepared=linker->PrepareModule(path,&error); Check(prepared && !error,"frozen A captured without effects"); FrozenModuleRecords(prepared->Exports(),0);
 auto after_prepare=linker->FrozenEffectsForTest(); auto expected_prepare=before_prepare; ++expected_prepare.reads; expected_prepare.read_bytes+=0x9200; Check(after_prepare==expected_prepare,"frozen A preparation only reads captured bytes");
 auto padded_image=a;
 const Elf64_Phdr padded_rw{PT_LOAD,PF_R|PF_W,0x8000,0x4000,0x4000,0x800,0x878,0x4000};
 std::memcpy(padded_image.data()+64+sizeof(Elf64_Phdr),&padded_rw,sizeof(padded_rw));
 const auto mutations_before_padding=VM::DirectPm4MutationCallsForTest();
 const auto padded=linker->PrepareModule(path,&error,&padded_image);
 ++expected_prepare.reads; expected_prepare.read_bytes+=a.size();
 Check(padded && !error && linker->FrozenEffectsForTest()==expected_prepare && VM::DirectPm4MutationCallsForTest()==mutations_before_padding,"runtime frozen suffix after eight bytes of padding is admitted without runtime effects");
 auto crossing_image=a;
 const Elf64_Phdr crossing_rw{PT_LOAD,PF_R|PF_W,0x8000,0x4000,0x4000,0x800,0x3fb8,0x4000}, crossing_suffix{PT_LOAD,0,0x7fc0,0x7fc0,0x7fc0,0x80,0x80,0x4000};
 std::memcpy(crossing_image.data()+64+sizeof(Elf64_Phdr),&crossing_rw,sizeof(crossing_rw)); std::memcpy(crossing_image.data()+64+5*sizeof(Elf64_Phdr),&crossing_suffix,sizeof(crossing_suffix));
 const auto crossing=linker->PrepareModule(path,&error,&crossing_image);
 ++expected_prepare.reads; expected_prepare.read_bytes+=a.size();
 Check(crossing && !error && linker->FrozenEffectsForTest()==expected_prepare && VM::DirectPm4MutationCallsForTest()==mutations_before_padding,"runtime frozen padded suffix crossing the last RW page is admitted without runtime effects");
 Elf64_Phdr overlapping_suffix{PT_LOAD,0,0x887f,0x487f,0x487f,0x80,0x80,0x4000}; std::memcpy(b.data()+64+5*sizeof(Elf64_Phdr),&overlapping_suffix,sizeof(overlapping_suffix)); write(b,"wb");
 const auto before_overlap=linker->FrozenEffectsForTest(); const auto mutation_before_overlap=VM::DirectPm4MutationCallsForTest(); auto rejected_overlap=linker->PrepareModule(path,&error); auto expected_overlap=before_overlap; ++expected_overlap.reads; expected_overlap.read_bytes+=0x9200;
 Check(!rejected_overlap && error && std::string_view(error)=="FROZEN_LOAD_OVERLAP" && linker->FrozenEffectsForTest()==expected_overlap && VM::DirectPm4MutationCallsForTest()==mutation_before_overlap,"frozen congruent suffix one byte into RW BSS refused before all runtime effects");
 std::memcpy(b.data()+64+5*sizeof(Elf64_Phdr),a.data()+64+5*sizeof(Elf64_Phdr),sizeof(Elf64_Phdr));
 Elf64_Phdr nonempty_tls{PT_TLS,PF_R,0,0,0,0,1,0}; std::memcpy(b.data()+64+4*sizeof(Elf64_Phdr),&nonempty_tls,sizeof(nonempty_tls)); write(b,"wb");
 const auto before_tls=linker->FrozenEffectsForTest(); const auto mutation_before_tls=VM::DirectPm4MutationCallsForTest(); auto rejected_tls=linker->PrepareModule(path,&error); auto expected_tls=before_tls; ++expected_tls.reads; expected_tls.read_bytes+=0x9200;
 Check(!rejected_tls && error && std::string_view(error)=="FROZEN_TLS_PROCPARAM" && linker->FrozenEffectsForTest()==expected_tls && VM::DirectPm4MutationCallsForTest()==mutation_before_tls,"frozen nonempty TLS refused before all runtime effects");
 std::memcpy(b.data()+64+4*sizeof(Elf64_Phdr),a.data()+64+4*sizeof(Elf64_Phdr),sizeof(Elf64_Phdr));
 write(b,"wb"); // Same inode is truncated and overwritten after A capture, defeating an fd-only implementation.
 std::ifstream input(path,std::ios::binary); std::vector<uint8_t> actual_b(b.size()); input.read(reinterpret_cast<char*>(actual_b.data()),std::streamsize(actual_b.size())); Check(input.gcount()==std::streamsize(b.size()) && actual_b==b && input.peek()==std::char_traits<char>::eof() && !input.bad(),"frozen B fully read back"); input.close();
 const auto hash_a=XXH64(a.data(),a.size(),0),hash_b=XXH64(b.data(),b.size(),0); Check(hash_a!=hash_b,"frozen A/B bytes differ");
 const auto before_b=linker->FrozenEffectsForTest(); const auto mutation_before_b=VM::DirectPm4MutationCallsForTest(); auto rejected=linker->PrepareModule(path,&error); const auto after_b=linker->FrozenEffectsForTest(); auto expected_b=before_b; ++expected_b.reads; expected_b.read_bytes+=0x9200;
 Check(!rejected && error && std::string_view(error)=="FROZEN_ST_NAME_RANGE" && after_b==expected_b && VM::DirectPm4MutationCallsForTest()==mutation_before_b,"frozen B actually captured, precise st_name refusal and all runtime deltas zero");
 // Same fixture, before any Run/child: preview obligations are never consumed.
 auto preview_image=a;
 const auto preview_put=[&](size_t offset,const auto& value) { std::memcpy(preview_image.data()+offset,&value,sizeof(value)); };
 Elf64_Phdr preview_dynamic{}; std::memcpy(&preview_dynamic,a.data()+64+2*sizeof(Elf64_Phdr),sizeof(preview_dynamic)); preview_dynamic.p_filesz=preview_dynamic.p_memsz=0x1a0; preview_put(64+2*sizeof(Elf64_Phdr),preview_dynamic);
 constexpr std::array<Elf64_Dyn,7> preview_tags{{{DT_INIT,{0x100}},{DT_FINI,{0x120}},{DT_INIT_ARRAY,{0}},{DT_INIT_ARRAYSZ,{0}},{DT_OS_ORIGINAL_FILENAME_1,{78}},{DT_PLTGOT,{0x4010}},{DT_NULL,{0}}}}; preview_put(0x8200+19*sizeof(Elf64_Dyn),preview_tags);
 const Elf64_Dyn preview_relasz{DT_RELASZ,{sizeof(Elf64_Rela)}}; preview_put(0x8200+9*sizeof(Elf64_Dyn),preview_relasz);
 const Elf64_Rela preview_relocation{0x4030,(uint64_t(4)<<32)|R_X86_64_GLOB_DAT,0}; preview_put(0x9180,preview_relocation);
 write(preview_image,"wb"); const auto before_preview=linker->FrozenEffectsForTest(); const auto mutations_preview=VM::DirectPm4MutationCallsForTest(); auto preview=linker->PrepareModule(path,&error); auto expected_preview=before_preview; ++expected_preview.reads; expected_preview.read_bytes+=0x9200;
 Check(preview && !error && linker->FrozenEffectsForTest()==expected_preview,"frozen init/reloc preview owns metadata without runtime effects"); FrozenModuleRecords(preview->Exports(),0);
 Check(!linker->LoadProgram(std::move(preview),&error) && error && std::string_view(error)=="FROZEN_INIT_UNSUPPORTED" && linker->FrozenEffectsForTest()==expected_preview && VM::DirectPm4MutationCallsForTest()==mutations_preview,"frozen preview consumption refused before PreChild and every runtime delta");
 const Elf64_Dyn relocation_only_end{DT_NULL,{0}}; preview_put(0x8200+19*sizeof(Elf64_Dyn),relocation_only_end); write(preview_image,"wb");
 auto relocation_only=linker->PrepareModule(path,&error); ++expected_preview.reads; expected_preview.read_bytes+=0x9200;
 Check(relocation_only && !error && linker->FrozenEffectsForTest()==expected_preview,"frozen relocation-only preview prepared without runtime effects");
 Check(!linker->LoadProgram(std::move(relocation_only),&error) && error && std::string_view(error)=="FROZEN_RELOCATIONS_UNSUPPORTED" && linker->FrozenEffectsForTest()==expected_preview && VM::DirectPm4MutationCallsForTest()==mutations_preview,"frozen relocation-only consumption refused before PreChild and every runtime delta");
 const Elf64_Rela invalid_index{0x4030,(uint64_t(9)<<32)|R_X86_64_GLOB_DAT,0}; preview_put(0x9180,invalid_index); write(preview_image,"wb"); auto invalid_preview=linker->PrepareModule(path,&error); ++expected_preview.reads; expected_preview.read_bytes+=0x9200;
 Check(!invalid_preview && error && std::string_view(error)=="FROZEN_RELOCATION_SYMBOL" && linker->FrozenEffectsForTest()==expected_preview && VM::DirectPm4MutationCallsForTest()==mutations_preview,"frozen relocation invalid index refused during pure preparation");
 const auto before_load=linker->FrozenEffectsForTest(); auto* loaded=linker->LoadProgram(std::move(prepared),&error); Check(loaded && !error && !prepared,"frozen A uniquely consumed through real LoadProgram");
 auto expected_load=before_load; ++expected_load.programs; ++expected_load.ids; ++expected_load.allocations; ++expected_load.registrations; expected_load.copies+=3; ++expected_load.code_ranges; expected_load.protections+=2; ++expected_load.flexible_charges;
 Check(linker->FrozenEffectsForTest()==expected_load && loaded->load_count==0 && loaded->base_size==0x8880 && loaded->base_size_aligned==0xc000 && loaded->mapped_size==0xc000 && loaded->flexible_size==0x4000 && linker->FindProgramById(loaded->unique_id)==loaded,"frozen exact single allocation, ID and registration without refcount/init/relocation");
 const auto base=loaded->base_vaddr;
 Check(std::memcmp(Common::GuestMemory::Pointer<const void>(base+0x4880,0x80),a.data()+0x8880,0x80)==0 && *Common::GuestMemory::Pointer<const uint8_t>(base+0x4880,1)==0xa5,"frozen file-backed NoAccess suffix copies A without protection, code or flexible contribution");
 Check(loaded->tls.image_vaddr==base && !loaded->tls.init_size && !loaded->tls.image_size,"frozen empty TLS retains its base address and zero extent");
 Check(std::memcmp(Common::GuestMemory::Pointer<const void>(base,0x300),a.data()+0x4000,0x300)==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(base+0x4000,0x800),a.data()+0x8000,0x800)==0,"all loaded readable spans equal A including standard DT strings, not overwritten B");
 Check(*Common::GuestMemory::Pointer<const uint8_t>(base+0x100,1)==0xc3 && *Common::GuestMemory::Pointer<const uint64_t>(base+0x4010,8)==0x1122334455667788ull,"independent code/data A byte constants");
 Check(loaded->dynamic_info && loaded->dynamic_info->symbol_table_total_size==216 && loaded->dynamic_info->symbol_table[1].st_name==1 && loaded->dynamic_info->symbol_table[1].st_value==0x100 && std::string_view(loaded->dynamic_info->str_table+1)=="frozen-f#A#A" && loaded->dynamic_info->rela_table && loaded->dynamic_info->jmprela_table && !loaded->dynamic_info->rela_table_total_size && !loaded->dynamic_info->jmprela_table_size,"owned OS typed records and standard strings survive prepared owner consumption");
 const auto saved=directory/"saved-A.elf",dump=directory/"dump-A"; loaded->elf->Save(saved); loaded->elf->DbgDump(dump.string());
 Check(std::filesystem::file_size(saved)==0x9200 && std::filesystem::is_regular_file(dump/"shdr.txt") && !std::filesystem::exists(dump/"shdr_001"),"NOBITS saves no file bytes and dumps metadata only");
 std::ifstream saved_input(saved,std::ios::binary); Elf64_Ehdr saved_header{}; std::array<Elf64_Shdr,2> saved_sections{}; saved_input.read(reinterpret_cast<char*>(&saved_header),sizeof(saved_header)); Check(saved_input.gcount()==sizeof(saved_header) && saved_header.e_shoff==0x200 && saved_header.e_shnum==2 && saved_header.e_shentsize==sizeof(Elf64_Shdr),"NOBITS saved section table header preserved");
 saved_input.seekg(0x200); saved_input.read(reinterpret_cast<char*>(saved_sections.data()),sizeof(saved_sections)); Check(saved_input.gcount()==sizeof(saved_sections) && saved_sections[1].sh_type==SHT_NOBITS && saved_sections[1].sh_offset==0x9200 && saved_sections[1].sh_size==0x3800 && saved_sections[1].sh_addr==0x4800 && saved_sections[1].sh_flags==3 && saved_sections[1].sh_addralign==8,"NOBITS saved declared section preserved"); saved_input.close();
 FrozenModuleRecords(*loaded->export_symbols,base);
 Check(loaded->import_symbols->Records().size()==1 && loaded->import_symbols->Records()[0].name=="filtered[libAlpha_v3][libMod_v1.2][Func]" && loaded->import_symbols->Records()[0].vaddr==0,"legacy import population unchanged, no thunk allocated");
 std::printf("FROZEN_ELF_EXPORT_PASS size=37376 hash_kind=XXH64 hash_a=%016llx hash_b=%016llx B=FROZEN_ST_NAME_RANGE program_delta=1 id_delta=1 allocation_delta=1 registration_delta=1 runtime_scope=CPU_fixture_only GPU_NOT_RUN\n",(unsigned long long)hash_a,(unsigned long long)hash_b);
}
