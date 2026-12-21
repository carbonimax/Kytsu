bool GuestCmaskClear::Matches(const ImageInfo& info,const ImageViewInfo& candidate) const {
 return source.data==info.data && source.extent==info.extent && source.resources==info.resources && source.tile_mode==info.tile_mode && source.samples==info.samples && source.metadata.range==info.metadata.range && source.metadata.kind==info.metadata.kind && source.metadata.clear_word==info.metadata.clear_word && source.metadata.clear_register_valid==info.metadata.clear_register_valid && source.guest_format==info.guest_format && source.pitch==info.pitch && view==candidate;
}
static const char* GuestColorLayout(const TextureCache::ImageDesc& desc) {
 const auto& i=desc.info; const auto& v=desc.view_info;
 if (desc.type!=TextureCache::BindingType::RenderTarget || i.metadata.compression!=VideoOutCompression::Uncompressed || i.HasStencil() || i.IsDepth() || i.type!=Prospero::ImageType::kColor2D || i.samples!=1 || i.tile_mode!=Prospero::TileMode::kRenderTarget || i.extent.depth!=1 || i.resources.levels!=1 || i.resources.layers!=1 || v.base_level || v.level_count!=1 || v.base_layer || v.layer_count!=1 || v.type!=vk::ImageViewType::e2D) return "cmask-layout";
 return nullptr;
}
const char* TextureCache::PlanGuestCmaskClear(const ImageDesc& desc,GuestCmaskClear& plan) {
 using namespace LibKernel::Memory;
 plan={};
 if (const auto* why=GuestColorLayout(desc)) return why;
 const auto& i=desc.info; const auto range=i.metadata.range;
 if (i.metadata.kind!=ImageMetadataKind::Cmask) return "cmask-layout";
 TileSizeAlign layout{};
 if (!i.data.Valid() || !TileGetCmaskSize(i.extent.width,i.extent.height,1,1,layout) || !range.Valid() || range.size!=layout.size || range.address%layout.align || range.size>2u*1024u*1024u) return "cmask-range";
 if (range.address<i.data.End() && i.data.address<range.End()) return "cmask-target-overlap";
 auto status=AcquireDirectGpuWriteSpan(range.address,range.size,plan.keys);
 if (status==DirectCpuStatus::Ready) status=PrepareDirectCpu(plan.keys);
 if (status==DirectCpuStatus::RetryMutation || status==DirectCpuStatus::RetryAuthority) return kGuestPlanRetry;
 if (status!=DirectCpuStatus::Ready) return "cmask-owner-or-coherence";
 plan.bytes.resize(range.size);
 if (plan.keys.CopyGpuWriteBacking(plan.bytes)!=DirectCpuStatus::Ready) return "cmask-read";
 const auto code=plan.bytes.front();
 if (!std::all_of(plan.bytes.begin(),plan.bytes.end(),[code](auto c){return c==code;})) return "cmask-nonuniform";
 if (code!=0 && code!=0xff) return "cmask-code";
 if (!code && !DecodeColorClear(desc,code,plan.clear)) return "cmask-clear-format";
 plan.source=i; plan.view=desc.view_info; plan.ready=true;
 return nullptr;
}
const char* TextureCache::PlanGuestDccZeroClear(const ImageDesc& desc,uint64_t cmask_address,uint64_t cmask_size,GuestCmaskClear& plan) {
 using namespace LibKernel::Memory;
 plan={};
 // Any view format: 0xff needs no decode, and DecodeColorClear refuses a clear it cannot express (dcc-zero-format).
 if (GuestColorLayout(desc) || desc.info.metadata.kind!=ImageMetadataKind::Dcc) return "dcc-zero-layout";
 const auto& i=desc.info; const auto dcc=i.metadata.range;
 TileSizeAlign dcc_layout{},cmask_layout{};
 // No CMASK plane (fast clear disabled): DCC alone holds the keys.
 const bool has_cmask=cmask_size!=0;
 if (!i.data.Valid() || !TileGetDccSize(i.extent.width,i.extent.height,1,i.bytes_per_block,1,i.tile_mode,dcc_layout,0) || !dcc.Valid() || dcc.size!=dcc_layout.size || dcc.address%dcc_layout.align || dcc.size>2u*1024u*1024u || (has_cmask && (!TileGetCmaskSize(i.extent.width,i.extent.height,1,1,cmask_layout) || cmask_size!=cmask_layout.size || !GuestRange{cmask_address,cmask_size}.Valid() || cmask_address%cmask_layout.align || cmask_size>2u*1024u*1024u))) return "dcc-zero-range";
 const auto overlap=[](GuestRange a,GuestRange b){return a.address<b.End() && b.address<a.End();};
 if (overlap(dcc,i.data) || (has_cmask && (overlap({cmask_address,cmask_size},i.data) || overlap(dcc,{cmask_address,cmask_size})))) return "dcc-zero-overlap";
 const auto refusal=[](DirectCpuStatus status,const char* stage) -> const char* {
  if (status==DirectCpuStatus::Ready) return nullptr;
  if (status==DirectCpuStatus::RetryMutation || status==DirectCpuStatus::RetryAuthority) return kGuestPlanRetry;
  std::fprintf(stderr,"GUEST_DRAW_DCC_LEASE stage=%s status=%u\n",stage,unsigned(status));
  return stage;
 };
 if (const auto* reason=refusal(AcquireDirectGpuWriteSpan(dcc.address,dcc.size,plan.keys),"dcc-zero-dcc-acquire")) return reason;
 if (const auto* reason=refusal(PrepareDirectCpu(plan.keys),"dcc-zero-dcc-prepare")) return reason;
 if (has_cmask) {
  if (const auto* reason=refusal(AcquireDirectGpuCmaskSpan(cmask_address,cmask_size,plan.keys,plan.auxiliary),"dcc-zero-cmask-acquire")) return reason;
  if (const auto* reason=refusal(PrepareDirectCpu(plan.auxiliary),"dcc-zero-cmask-prepare")) return reason;
 }
 plan.bytes.resize(dcc.size); plan.auxiliary_bytes.resize(cmask_size);
 if (plan.keys.CopyGpuWriteBacking(plan.bytes)!=DirectCpuStatus::Ready || (has_cmask && plan.auxiliary.CopyGpuWriteBacking(plan.auxiliary_bytes)!=DirectCpuStatus::Ready)) return "dcc-zero-read";
 const auto code=plan.bytes.front();
 const auto mismatch=std::find_if(plan.bytes.begin(),plan.bytes.end(),[code](auto c){return c!=code;});
 if (mismatch!=plan.bytes.end() || (code!=0x00 && code!=0x20 && code!=0x40 && code!=0xff)) {
  const auto count=[&](uint8_t key){return (unsigned long long)std::count(plan.bytes.begin(),plan.bytes.end(),key);};
  std::fprintf(stderr,"GUEST_DRAW_DCC_KEYS address=%llx size=%llx first=%02x uniform=%u first_mismatch=%llx keys_00=%llu keys_20=%llu keys_40=%llu keys_ff=%llu\n",(unsigned long long)dcc.address,(unsigned long long)dcc.size,unsigned(code),unsigned(mismatch==plan.bytes.end()),(unsigned long long)(mismatch-plan.bytes.begin()),count(0x00),count(0x20),count(0x40),count(0xff));
  return "dcc-zero-keys";
 }
 // 0xff: uncompressed, the data holds the image and there is nothing to clear (MaterializeColorClear and the publication skip it).
 if (!std::all_of(plan.auxiliary_bytes.begin(),plan.auxiliary_bytes.end(),[](auto c){return c==0xff;})) return "dcc-zero-cmask";
 std::vector<uint8_t> second_dcc(plan.bytes.size()),second_cmask(plan.auxiliary_bytes.size());
 if (plan.keys.CopyGpuWriteBacking(second_dcc)!=DirectCpuStatus::Ready || (has_cmask && plan.auxiliary.CopyGpuWriteBacking(second_cmask)!=DirectCpuStatus::Ready) || second_dcc!=plan.bytes || second_cmask!=plan.auxiliary_bytes) return "dcc-zero-changed";
 // 0x20 takes the target's CB clear register word, which this render-target description carries.
 if (code!=0xff && !DecodeColorClear(desc,code,plan.clear)) return "dcc-zero-format";
 plan.source=i; plan.view=desc.view_info; plan.ready=true;
 return nullptr;
}
bool TextureCache::GuestCmaskClearCurrent(const GuestCmaskClear& plan) {
 if (!plan.ready || plan.bytes.empty()) return false;
 std::vector<uint8_t> current(plan.bytes.size());
 if (plan.keys.CopyGpuWriteBacking(current)!=LibKernel::Memory::DirectCpuStatus::Ready || current!=plan.bytes) return false;
 if (!plan.auxiliary_bytes.empty()) {
  current.resize(plan.auxiliary_bytes.size());
  if (plan.auxiliary.CopyGpuWriteBacking(current)!=LibKernel::Memory::DirectCpuStatus::Ready || current!=plan.auxiliary_bytes) return false;
 }
 return true;
}
void TextureCache::PublishGuestCmaskClear(GuestCmaskClear& plan) {
 using namespace LibKernel::Memory;
 if (!GuestCmaskClearCurrent(plan)) EXIT("GUEST_DRAW_REFUSED phase=metadata_changed\n");
 const auto publish=[&](const DirectCpuLease& lease,std::vector<uint8_t>& bytes) {
  if (bytes.empty() || bytes.front()==0xff) return;
  const auto size=lease.Width();
  Buffer result(m_graphics,m_scheduler,MemoryUsage::Download,0,vk::BufferUsageFlagBits::eTransferDst,size);
  if (result.Mapped().size()<size) EXIT("GUEST_DRAW_REFUSED phase=metadata_buffer\n");
  result.Fill(0,size,UINT32_MAX);
  vk::BufferMemoryBarrier barrier{};
  barrier.srcAccessMask=vk::AccessFlagBits::eTransferWrite; barrier.dstAccessMask=vk::AccessFlagBits::eHostRead;
  barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
  barrier.buffer=result.Handle(); barrier.size=size;
  m_scheduler.Current().Handle().pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,vk::PipelineStageFlagBits::eHost,{},0,nullptr,1,&barrier,0,nullptr);
  auto status=WaitDirectCpuWriteCompletion(lease,"draw_cmask");
  if (status!=DirectCpuStatus::Ready) EXIT("GUEST_DRAW_REFUSED phase=metadata_retirement\n");
  result.Invalidate(0,size);
  if (!GuestCmaskClearCurrent(plan)) EXIT("GUEST_DRAW_REFUSED phase=metadata_changed\n");
  status=lease.PublishGpuWriteSpan(result.Mapped().first(size));
  if (status!=DirectCpuStatus::Ready) EXIT("GUEST_DRAW_REFUSED phase=metadata_publication\n");
  std::fill(bytes.begin(),bytes.end(),0xff);
 };
 publish(plan.keys,plan.bytes);
 publish(plan.auxiliary,plan.auxiliary_bytes);
}
bool TextureCache::DownloadGuestDraw(const LibKernel::Memory::DirectCpuLease& lease,
                                     std::span<const uint8_t> before,std::span<uint8_t> staged) {
 using namespace LibKernel::Memory;
 const auto size=lease.Width();
 if (staged.empty() ? !before.empty() : staged.size()!=size || before.size()!=size) EXIT("GUEST_DRAW_REFUSED phase=target_snapshot_shape\n");
 Buffer result(m_graphics,m_scheduler,MemoryUsage::Download,0,vk::BufferUsageFlagBits::eTransferDst|vk::BufferUsageFlagBits::eTransferSrc|vk::BufferUsageFlagBits::eStorageBuffer,size);
 const auto selected=RecordGuestDrawDownload(lease,result,before);
 if (!selected) return false;
 if (WaitDirectCpuWriteCompletion(lease,"draw_readback")!=DirectCpuStatus::Ready) EXIT("GUEST_DRAW_REFUSED phase=target_retirement\n");
 CompleteGuestDrawDownload(selected,lease,result,staged);
 return true;
}

void TextureCache::StageGuestDrawReadbacks(std::span<const LibKernel::Memory::DirectGpuDrawAttachment> planes, std::span<std::vector<uint8_t>> staged, const LibKernel::Memory::DirectCpuLease& metadata) {
 using namespace LibKernel::Memory;
 EXIT_IF(planes.size()!=staged.size() || planes.size()>2);
 std::array<std::unique_ptr<Buffer>,2> results;
 std::array<ImageId,2> images{};
 std::array<const DirectCpuLease*,3> leases{&metadata};
 size_t count=1;
 const auto retire=[&](const DirectCpuLease*) {
  if (WaitDirectCpuDrawBatchCompletion(std::span(leases).first(count),"draw_htile")!=DirectCpuStatus::Ready)
   EXIT("GUEST_DRAW_REFUSED phase=depth_htile_retirement\n");
 };
 // Keep staging alive until any recorded copy retires.
 std::unique_ptr<const DirectCpuLease,decltype(retire)> completion(&metadata,retire);
 for (size_t i=0;i<planes.size();++i) {
  if (staged[i].empty()) continue;
  const auto* lease=planes[i].lease;
  EXIT_IF(!lease || staged[i].size()!=lease->Width() || planes[i].before.size()!=lease->Width());
  const auto flags=vk::BufferUsageFlagBits::eTransferDst|vk::BufferUsageFlagBits::eTransferSrc|vk::BufferUsageFlagBits::eStorageBuffer;
  results[i]=std::make_unique<Buffer>(m_graphics,m_scheduler,MemoryUsage::Download,0,flags,lease->Width());
  leases[count++]=lease;
  images[i]=RecordGuestDrawDownload(*lease,*results[i],planes[i].before);
  if (!images[i]) EXIT("GUEST_DRAW_REFUSED phase=depth_htile_plane_missing plane=%zu\n",i);
 }
 completion.reset();
 for (size_t i=0;i<planes.size();++i) if (images[i])
  CompleteGuestDrawDownload(images[i],*planes[i].lease,*results[i],staged[i]);
}

ImageId TextureCache::RecordGuestDrawDownload(const LibKernel::Memory::DirectCpuLease& lease, Buffer& result, std::span<const uint8_t> before) {
 using namespace LibKernel::Memory;
 const auto address=lease.GuestAddress(),size=lease.Width();
 if (lease.Access()!=DirectCpuAccess::GpuDrawWriteSpan) EXIT("GUEST_DRAW_REFUSED phase=target_lease\n");
 if (result.Mapped().size()<size) EXIT("GUEST_DRAW_REFUSED phase=target_padding\n");
 if (before.empty()) {
  if (lease.CopyGpuWriteBacking(result.Mapped().first(size))!=DirectCpuStatus::Ready) EXIT("GUEST_DRAW_REFUSED phase=target_padding\n");
 } else {
  std::ranges::copy(before,result.Mapped().begin());
 }
 result.Flush(0,size);
 ImageId selected{};
 {
  std::scoped_lock lock(m_lock);
  for (const auto id:FindImagesInRegion(address,size)) {
   const auto& image=m_slot_images[id];
   // The lease check left no GPU-dirty image here: an unwritten image belongs to an abandoned draw.
   if (!image.IsGpuModified()) continue;
   // A stencil association has no backing: its plane is the stencil aspect of its depth owner.
   const auto* owner=image.depth_id ? m_slot_images.try_get(image.depth_id) : nullptr;
   const bool plane_shape=owner ? owner->registered && owner->backing.image && owner->backing.samples==1 && !owner->info.metadata.stencil_compressed && image.info.IsTiled() : CanDownload(image);
   if (selected || image.info.data.address!=address || image.info.data.size!=size || image.info.HasMetadata() || !image.SafeToDownload() || !plane_shape) EXIT("GUEST_DRAW_REFUSED phase=target_download_shape\n");
   selected=id;
  }
  if (!selected) return {};
  auto& image=m_slot_images[selected];
  if (image.depth_id) {
   // Inverse of the UploadImage stencil path: aspect copies shifted to the association's layers.
   auto copies=image.info.BufferCopies();
   for (auto& copy:copies) copy.imageSubresource.baseArrayLayer+=image.stencil_subresources.base_layer;
   const auto linear=m_tiler.GetScratchBuffer(image.info.LinearSize(),result.Handle());
   m_slot_images[image.depth_id].Download(copies,linear.buffer,0,linear.size);
   m_tiler.Tile(linear.buffer,0,linear.size,result.Handle(),0,size,image.info);
  } else {
   DownloadImage(image,result,0,size,image.info.resources.levels,lease.ReadbackCpuAccess());
  }
 }
 vk::BufferMemoryBarrier barrier{};
 barrier.srcAccessMask=vk::AccessFlagBits::eTransferWrite|vk::AccessFlagBits::eShaderWrite; barrier.dstAccessMask=vk::AccessFlagBits::eHostRead;
 barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
 barrier.buffer=result.Handle(); barrier.size=size;
 m_scheduler.Current().Handle().pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,vk::PipelineStageFlagBits::eHost,{},0,nullptr,1,&barrier,0,nullptr);
 return selected;
}

void TextureCache::CompleteGuestDrawDownload(ImageId selected, const LibKernel::Memory::DirectCpuLease& lease, Buffer& result, std::span<uint8_t> staged) {
 using namespace LibKernel::Memory;
 const auto address=lease.GuestAddress(),size=lease.Width();
 result.Invalidate(0,size);
 {
  std::scoped_lock lock(m_lock);
  auto* image=m_slot_images.try_get(selected);
  if (!image || !image->registered || image->info.data.address!=address || image->info.data.size!=size || !image->SafeToDownload()) EXIT("GUEST_DRAW_REFUSED phase=target_incarnation\n");
  if (staged.empty()) {
   const auto status=lease.PublishGpuWriteSpan(result.Mapped().first(size));
   if (status!=DirectCpuStatus::Ready) EXIT("GUEST_DRAW_REFUSED phase=target_publication\n");
  } else {
   std::ranges::copy(result.Mapped().first(size),staged.begin());
  }
  image->ClearGpuModified();
 }
}

const char* TextureCache::PrepareSetFlipMemory(std::span<const LibKernel::Memory::AgcSetFlipView> views,bool invalidate) {
 std::unique_lock lock(m_lock,std::try_to_lock);
 if (!lock.owns_lock()) return "AGC_SET_FLIP_RETRY_AUTHORITY";
 for (const auto& view:views) for (auto id:FindImagesInPages(view.address,view.size)) if (m_slot_images[id].IsGpuModified()) return "AGC_SET_FLIP_IMAGE_READBACK_UNQUALIFIED";
 if (invalidate) for (const auto& view:views) InvalidateMemoryLocked(view.address,view.size,RefreshProf::HostWrite);
 return nullptr;
}
const char* TextureCache::WithLoaderCpuWrite(std::span<const LibKernel::Memory::AgcSetFlipView> views,const std::function<const char*()>& effect) {
 std::unique_lock lock(m_lock,std::try_to_lock);
 if (!lock.owns_lock()) return "LOADER_WRITE_TEXTURE_BUSY";
 for (const auto& view:views) for (auto id:FindImagesInPages(view.address,view.size)) if (m_slot_images[id].IsGpuModified()) return "LOADER_WRITE_TEXTURE_GPU_DIRTY";
 // Untracking may cover an entire clean image; its CPU-dirty flag forces the next upload.
 for (const auto& view:views) InvalidateMemoryLocked(view.address,view.size,RefreshProf::HostWrite);
 for (const auto& view:views) for (auto id:FindImagesInPages(view.address,view.size)) {
  const auto& image=m_slot_images[id];
  if (image.IsGpuModified() || (image.IsTracked() && Common::AlignDown(image.track_addr,TRACKER_PAGE_SIZE)<view.address+view.size && view.address<Common::AlignUp(image.track_addr_end,TRACKER_PAGE_SIZE))) return "LOADER_WRITE_TEXTURE_WATCHED";
 }
 return effect();
}
const char* TextureCache::WithSetFlipCpuWrite(std::span<const LibKernel::Memory::AgcSetFlipView> views,const std::function<const char*()>& effect) {
 std::unique_lock lock(m_lock,std::try_to_lock);
 if (!lock.owns_lock()) return "AGC_SET_FLIP_RETRY_AUTHORITY";
 for (size_t index=0;index<views.size();++index) {
  const auto& view=views[index];
  for (auto id:FindImagesInPages(view.address,view.size)) {
   const auto& image=m_slot_images[id];
   const bool watched=image.IsTracked() && Common::AlignDown(image.track_addr,TRACKER_PAGE_SIZE)<view.address+view.size && view.address<Common::AlignUp(image.track_addr_end,TRACKER_PAGE_SIZE);
   const bool gpu_dirty=image.IsGpuModified();
   if (gpu_dirty || watched) {
    LibKernel::Memory::GpuCodeRefuse("scope.texture.destination","view_count,view_index,address,size,image_id,image_address,image_size,watched,gpu_dirty,none",{views.size(),index,view.address,view.size,id.index,image.info.data.address,image.info.data.size,uint64_t(watched),uint64_t(gpu_dirty),0},"AGC_SET_FLIP_CPU_DESTINATION",nullptr,LibKernel::Memory::DirectCpuStatus::CoherenceUnavailable);
    return "AGC_SET_FLIP_CPU_DESTINATION";
   }
  }
 }
 return effect();
}
const char* TextureCache::GuestDccReadRefusal(const ImageInfo& info,[[maybe_unused]] bool written) noexcept {
 // A write goes to the uncompressed host image, as natively; the batch then publishes the data and 0xff keys.
 if (info.metadata.kind!=ImageMetadataKind::Dcc || info.HasStencil() || info.IsDepth() || info.samples!=1 || info.resources.levels!=1) return "compute.resources.image_shape";
 // The native DCC layout is 4 KiB aligned (TileGetDccSize); a shifted range would scan bytes that are not this image's keys.
 if (!info.metadata.range.Valid() || info.metadata.range.address%4096 || info.metadata.range.size%4) return "compute.resources.image_dcc_range";
 return nullptr;
}
const char* TextureCache::GuestImageShapeRefusal(const ImageInfo& info,bool written) noexcept {
 // A read depth image is rebuilt from the guest bytes the biased draws published: their images are unmapped at draw end, and an
 // unwritten depth plane keeps its guest bytes. A stencil plane, multisampling or a compute depth write stay refused.
 if (info.HasMetadata()) return GuestDccReadRefusal(info,written);
 return info.HasStencil() || info.samples!=1 || (info.IsDepth() && written) ? "compute.resources.image_shape" : nullptr;
}
bool TextureCache::GuestDccUncompressed(std::span<const uint8_t> keys) noexcept {
 return !keys.empty() && std::all_of(keys.begin(),keys.end(),[](auto key){return key==0xff;});
}
const char* TextureCache::ResidentColorKeysShape(const ImageDesc& desc,uint64_t cmask_address,uint64_t cmask_size) {
 if (const auto* why=GuestColorLayout(desc)) return why;
 const auto& i=desc.info; const auto keys=i.metadata.range;
 const auto overlap=[](GuestRange a,GuestRange b){return a.address<b.End() && b.address<a.End();};
 TileSizeAlign layout{},cmask{};
 const bool dcc=i.metadata.kind==ImageMetadataKind::Dcc;
 if (dcc ? !TileGetDccSize(i.extent.width,i.extent.height,1,i.bytes_per_block,1,i.tile_mode,layout,0) : i.metadata.kind!=ImageMetadataKind::Cmask || !TileGetCmaskSize(i.extent.width,i.extent.height,1,1,layout)) return "keys-layout";
 if (!i.data.Valid() || !keys.Valid() || keys.size!=layout.size || keys.address%layout.align || keys.size>2u*1024u*1024u) return "keys-range";
 if (overlap(keys,i.data)) return "keys-target-overlap";
 if (!cmask_size) return nullptr;
 const GuestRange auxiliary{cmask_address,cmask_size};
 if (!dcc || !TileGetCmaskSize(i.extent.width,i.extent.height,1,1,cmask) || cmask_size!=cmask.size || !auxiliary.Valid() || cmask_address%cmask.align || cmask_size>2u*1024u*1024u) return "cmask-range";
 if (overlap(auxiliary,i.data) || overlap(keys,auxiliary)) return "cmask-overlap";
 return nullptr;
}
bool TextureCache::GuestDccRegisterClear(std::span<const uint8_t> keys) noexcept {
 return !keys.empty() && std::all_of(keys.begin(),keys.end(),[](auto key){return key==0x20;});
}
bool TextureCache::GuestDccConstantClear(const ImageDesc& desc,std::span<const uint8_t> keys,vk::ClearColorValue& clear) {
 // 0x20 decodes only for a render target, 0xff never: both stay on their own paths.
 return !keys.empty() && std::all_of(keys.begin(),keys.end(),[&](auto key){return key==keys.front();}) && DecodeColorClear(desc,keys.front(),clear);
}
void TextureCache::ClearGuestDccConstant(ImageId id,const ImageDesc& desc,const vk::ClearColorValue& color) {
 std::scoped_lock lock(m_lock);
 const auto& image=m_slot_images[id];
 // Uniform keys clear every slice, so the image must be exactly the described data.
 if (image.info.data!=desc.info.data || image.info.IsVolume() || image.info.samples!=1) throw std::runtime_error("GUEST_COMPUTE_REFUSED phase=image_dcc_constant_shape");
 vk::ClearValue clear{};clear.color=color;
 ClearImage(m_scheduler.Current(),id,desc.view_info.format,{vk::ImageAspectFlagBits::eColor,0,1,0,image.backing.layers},clear);
 // shortcut: the host image differs from the raw guest data while the keys stay constant (no guest write under a read lease); a GPU-dirty flag would refuse the next biased batch (GuestComputeClean). Publish the clear once a biased path may write the keys.
 m_slot_images[id].ClearGpuModified();
}
static std::mutex g_guest_dcc_clear_mutex;
static std::map<uint64_t,uint64_t> g_guest_dcc_clears;
void TextureCache::NoteGuestDccClear(uint64_t dcc_address,uint64_t clear_word) {
 std::scoped_lock lock(g_guest_dcc_clear_mutex);g_guest_dcc_clears[dcc_address]=clear_word;
}
bool TextureCache::LastGuestDccClear(uint64_t dcc_address,uint64_t& clear_word) {
 std::scoped_lock lock(g_guest_dcc_clear_mutex);const auto found=g_guest_dcc_clears.find(dcc_address);if(found==g_guest_dcc_clears.end()) return false;clear_word=found->second;return true;
}
static std::set<uint64_t> g_guest_dcc_host_clears;
void TextureCache::NoteGuestDccHostClear(uint64_t dcc_address) {
 std::scoped_lock lock(g_guest_dcc_clear_mutex);g_guest_dcc_host_clears.insert(dcc_address);
}
bool TextureCache::GuestDccHostCleared(uint64_t dcc_address) {
 std::scoped_lock lock(g_guest_dcc_clear_mutex);return g_guest_dcc_host_clears.contains(dcc_address);
}
