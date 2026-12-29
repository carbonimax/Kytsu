// Part of the VulkanHarness class of ShaderRecompilerComputeTests.cpp.

  // The texels a shader wrote survive the garbage collector freeing their image.
  void CheckEvictedImageReload(bool write_back) {
    const char *name = write_back ? "EvictedImageReload" : "EvictedImageWrittenBeside";
    constexpr uintptr_t base = 0x0000000205000000ull;
    constexpr uint64_t allocation_size = 0x10000;
    constexpr u32 guest_texel = 0x11111111u;
    constexpr u32 gpu_texel = 0x22222222u;
    constexpr u32 newer_texel = 0x33333333u;
    enum class Write { None, Beside, Inside, Buffer };
    struct EvictionCase {
      const char *label;
      uint64_t offset;
      uint64_t size;
      Write write;
      uint64_t pressure;
      bool evicted;
      u32 expected;
      bool cached_buffer = false;
      bool landed = true; // the write-back finished before the image comes back
    };
    const std::vector<EvictionCase> cases =
        write_back
            ? std::vector<EvictionCase>{
                  {"no buffer", 0x4000, 0x1000, Write::None, 0, true, gpu_texel},
                  {"under a buffer", 0x4000, 0x1000, Write::None, 0, true, gpu_texel, true},
                  {"still pending", 0x4000, 0x1000, Write::None, 0, true, gpu_texel, false, false},
                  {"still pending under a buffer", 0x4000, 0x1000, Write::None, 0, true, gpu_texel,
                   true, false},
                  {"newer buffer write", 0x4000, 0x1000, Write::Buffer, 0, true, newer_texel, true}}
            : std::vector<EvictionCase>{
                  {"beside", 0x4800, 0x100, Write::Beside, UINT64_MAX, false, gpu_texel},
                  {"beside, pressure", 0x4800, 0x100, Write::Beside, 0, true, gpu_texel},
                  {"inside", 0x4800, 0x100, Write::Inside, UINT64_MAX, true, newer_texel},
                  {"inside, pressure", 0x4800, 0x100, Write::Inside, 0, true, newer_texel}};
    EnsureRuntimeContext();
    uint32_t failures = 0;
    for (const auto &test : cases) {
      int64_t direct_offset = -1;
      void *mapped = reinterpret_cast<void *>(base);
      Require(name, "direct mapping",
              Libs::LibKernel::Memory::KernelAllocateDirectMemory(
                  0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(), allocation_size, 0x10000,
                  0, &direct_offset) == 0 &&
                  Libs::LibKernel::Memory::KernelMapDirectMemory(&mapped, allocation_size, 0x3, 0x10,
                                                                direct_offset, 0x10000) == 0 &&
                  mapped == reinterpret_cast<void *>(base),
              "eviction allocation failed");
      std::ranges::fill(std::span(static_cast<u32 *>(mapped), allocation_size / sizeof(u32)),
                        guest_texel);
      {
        RenderContext context(m_runtime_context);
        context.InitializeGpu(nullptr);
        HW::Context registers{};
        HW::UserConfig user_config{};
        HW::Shader shaders{};
        auto &scheduler = context.GetCommandScheduler();
        scheduler.Begin(registers, user_config, shaders);
        context.MapMemory(base, allocation_size);
        auto &textures = context.GetTextureCache();
        auto &buffers = context.GetBufferCache();
        if (test.cached_buffer) {
          (void)buffers.ObtainBuffer(base, allocation_size, false);
        }
        const auto describe = [&] {
          return MakeLinearDesc(base + test.offset, test.size, vk::Format::eR32Uint,
                                Prospero::BufferFormat::k32UInt, Prospero::ImageType::kColor2D,
                                {static_cast<uint32_t>(test.size / sizeof(u32)), 1, 1}, 1, 4, 1);
        };
        auto desc = describe();
        const auto id = textures.FindImage(desc);
        (void)textures.FindTexture(id, desc);
        Require(name, "upload", ReadCachedTexel(name, context, id) == std::vector<u32>{guest_texel},
                "the image did not start with the guest's texels");
        Require(name, "GPU write",
                textures.ClearImageFromBuffer(scheduler.Current(), base + test.offset, test.size,
                                              gpu_texel) &&
                    textures.GetImage(id).IsGpuModified(),
                "the image was not written by the GPU");
        if (test.write == Write::Beside || test.write == Write::Inside) {
          textures.InvalidateMemory(base + 0x4000, sizeof(u32));
          Require(name, "maybe written", textures.GetImage(id).IsMaybeCpuDirty(),
                  "a CPU write beside the image left no doubt about its bytes");
        }
        if (test.write == Write::Inside) {
          const std::vector<u32> words(test.size / sizeof(u32), newer_texel);
          LibKernel::Memory::WriteBacking(base + test.offset, words.data(), test.size);
        }
        TextureCacheTestAccess::ConfigureGarbageCollection(textures, std::array{id}, 81,
                                                           test.pressure);
        textures.RunGarbageCollector();
        if (test.write == Write::Buffer) {
          const auto [buffer, offset] = buffers.ObtainBuffer(base + test.offset, test.size, true);
          buffer->Fill(offset, test.size, newer_texel);
        }
        if (test.landed) {
          scheduler.Finish();
          scheduler.DrainPriorityOperations();
        }
        const bool evicted = !TextureCacheTestAccess::Contains(textures, id);
        auto again = describe();
        const auto reloaded = textures.FindImage(again);
        (void)textures.FindTexture(reloaded, again);
        const auto texel = ReadCachedTexel(name, context, reloaded).front();
        std::printf("[gpu]     %-32s %s: evicted=%d texel=%08x\n", name, test.label, evicted, texel);
        failures += texel != test.expected || evicted != test.evicted;
        context.UnmapMemory(base, allocation_size);
        scheduler.Finish();
      }
      Require(name, "release",
              Libs::LibKernel::Memory::KernelMunmap(base, allocation_size) == 0 &&
                  Libs::LibKernel::Memory::KernelReleaseDirectMemory(direct_offset,
                                                                     allocation_size) == 0,
              "eviction allocation release failed");
    }
    Require(name, "texels", failures == 0,
            "an idle image lost its GPU-written texels, or replaced newer ones");
    std::printf("[gpu]     %-32s ok\n", name);
  }

  void CheckEvictedHtileState() {
    constexpr const char *name = "EvictedHtileState";
    constexpr uintptr_t base = 0x0000000205000000ull;
    constexpr uint64_t allocation_size = 0x20000;
    constexpr uint64_t htile = base + 0x10000;
    constexpr uint64_t htile_size = 0x80;
    constexpr uint32_t extent = 16;
    constexpr uint64_t depth_bytes = uint64_t{extent} * extent * sizeof(float);
    EnsureRuntimeContext();
    int64_t direct_offset = -1;
    void *mapped = reinterpret_cast<void *>(base);
    Require(name, "direct mapping",
            LibKernel::Memory::KernelAllocateDirectMemory(
                0, LibKernel::Memory::KernelGetDirectMemorySize(), allocation_size, 0x10000, 0,
                &direct_offset) == 0 &&
                LibKernel::Memory::KernelMapDirectMemory(&mapped, allocation_size, 0x3, 0x10,
                                                         direct_offset, 0x10000) == 0 &&
                mapped == reinterpret_cast<void *>(base),
            "depth allocation failed");
    std::memset(mapped, 0, allocation_size);
    {
      RenderContext context(m_runtime_context);
      HW::Context registers{};
      HW::UserConfig user_config{};
      HW::Shader shaders{};
      auto &scheduler = context.GetCommandScheduler();
      scheduler.Begin(registers, user_config, shaders);
      context.MapMemory(base, allocation_size);
      auto &textures = context.GetTextureCache();
      const auto depth_desc = [&](uint64_t address) {
        auto desc = MakeLinearDesc(address, depth_bytes, vk::Format::eD32Sfloat,
                                   Prospero::BufferFormat::k32Float,
                                   Prospero::ImageType::kColor2D, {extent, extent, 1}, 1, 4, 1);
        desc.type = BindingType::DepthTarget;
        desc.info.metadata.kind = ImageMetadataKind::Htile;
        desc.info.metadata.range = {htile, htile_size};
        desc.view_info.aspect = vk::ImageAspectFlagBits::eDepth;
        desc.view_info.usage = vk::ImageUsageFlagBits::eDepthStencilAttachment;
        return desc;
      };
      const auto bind = [&](uint64_t address) {
        auto desc = depth_desc(address);
        const auto id = textures.FindImage(desc);
        (void)textures.FindDepthTarget(id, desc);
        return id;
      };
      const auto draw_and_evict = [&](bool guest_write = false) {
        const auto id = bind(base);
        Require(name, "consumed clear", textures.TouchMeta(htile, 0, false),
                "the bound depth image has no clear state");
        if (guest_write) {
          textures.InvalidateMemory(base, sizeof(u32));
        }
        TextureCacheTestAccess::ConfigureGarbageCollection(textures, std::array{id}, 17, 0);
        textures.RunGarbageCollector();
        scheduler.Finish();
        scheduler.DrainPriorityOperations();
        Require(name, "eviction", !TextureCacheTestAccess::Contains(textures, id),
                "the GC kept the idle depth image");
        Require(name, "evicted HTile", !textures.IsMeta(htile),
                "the HTile of an evicted depth image still takes compute clears");
      };
      (void)bind(base);
      Require(name, "first bind", textures.IsMetaCleared(htile, 0),
              "a new depth image did not start cleared");
      draw_and_evict();
      (void)bind(base);
      Require(name, "bind after an eviction", !textures.IsMetaCleared(htile, 0),
              "an evicted depth image came back cleared");
      draw_and_evict();
      textures.InvalidateMemoryFromGPU(base, depth_bytes);
      textures.InvalidateMemory(base, sizeof(u32));
      (void)bind(base);
      Require(name, "bind after a depth write", !textures.IsMetaCleared(htile, 0),
              "a write to the memory of an evicted depth image brought its clear back");
      draw_and_evict(true);
      (void)bind(base);
      Require(name, "bind after a depth write and an eviction", !textures.IsMetaCleared(htile, 0),
              "a depth image with newer guest bytes came back cleared");
      draw_and_evict();
      textures.InvalidateMemoryFromGPU(htile + htile_size / 2, sizeof(u32));
      (void)bind(base);
      Require(name, "bind after an HTile write", textures.IsMetaCleared(htile, 0),
              "a GPU write to the HTile of an evicted depth image was missed");
      draw_and_evict();
      context.GetBufferCache().FillBuffer(htile + htile_size / 2, sizeof(u32), 0, false);
      (void)bind(base);
      Require(name, "bind after an HTile fill", textures.IsMetaCleared(htile, 0),
              "a fill of the HTile of an evicted depth image was missed");
      draw_and_evict();
      context.GetBufferCache().CopyBuffer(htile + htile_size / 2, base + 0xc000, sizeof(u32), false,
                                          false);
      (void)bind(base);
      Require(name, "bind after an HTile copy", textures.IsMetaCleared(htile, 0),
              "a copy into the HTile of an evicted depth image was missed");
      draw_and_evict();
      context.UnmapMemory(base, 0x4000);
      context.MapMemory(base, 0x4000);
      (void)bind(base);
      Require(name, "bind after an unmap", textures.IsMetaCleared(htile, 0),
              "new depth memory took over the clear state of an unmapped depth image");
      draw_and_evict();
      auto reuse = MakeLinearDesc(htile, sizeof(u32), vk::Format::eR32Uint,
                                  Prospero::BufferFormat::k32UInt, Prospero::ImageType::kColor2D,
                                  {1, 1, 1}, 1, 4, 1);
      const auto reused = textures.FindImage(reuse);
      (void)bind(base);
      Require(name, "bind after HTile memory reuse", textures.IsMetaCleared(htile, 0),
              "an image in the HTile memory left the clear state of the evicted depth image");
      draw_and_evict();
      TextureCacheTestAccess::DeleteImage(textures, reused);
      (void)bind(base);
      Require(name, "bind after an aliased eviction", textures.IsMetaCleared(htile, 0),
              "the clear state was kept under an image that can write the HTile memory");
      draw_and_evict();
      auto color = MakeLinearDesc(base + 0x4000, depth_bytes, vk::Format::eR32Uint,
                                  Prospero::BufferFormat::k32UInt,
                                  Prospero::ImageType::kColor2D, {extent, extent, 1}, 1, 4, 1);
      color.info.metadata.kind = ImageMetadataKind::Dcc;
      color.info.metadata.range = {htile, 0x1000};
      (void)textures.FindImage(color);
      (void)bind(base);
      Require(name, "bind after color metadata reuse", textures.IsMetaCleared(htile, 0),
              "color metadata in the HTile memory left the clear state of an evicted image");
      draw_and_evict();
      (void)bind(base + 0x8000);
      Require(name, "other depth image", textures.IsMetaCleared(htile, 0),
              "a depth image took over the clear state of another one");
      context.UnmapMemory(base, allocation_size);
      scheduler.Finish();
    }
    Require(name, "release",
            LibKernel::Memory::KernelMunmap(base, allocation_size) == 0 &&
                LibKernel::Memory::KernelReleaseDirectMemory(direct_offset, allocation_size) == 0,
            "depth allocation release failed");
    std::printf("[gpu]     %-32s ok\n", name);
  }

