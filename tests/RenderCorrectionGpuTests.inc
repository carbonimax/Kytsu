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

