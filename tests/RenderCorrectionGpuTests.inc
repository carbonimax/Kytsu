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

  // A 64x64 color, depth and stencil target drawn with a shader that needs no buffers: vertices 0-3
  // are a strip over columns 0-15, 4-7 one over columns 32-47 (only the low three bits count).
  struct CorrectionDraws {
    static constexpr uintptr_t base = 0x0000000205000000ull;
    static constexpr uint64_t allocation_size = 0x200000;
    static constexpr uint32_t extent = 64;
    static constexpr uint64_t depth_address = base + 0x40000;
    static constexpr uint64_t stencil_address = base + 0x80000;
    static constexpr float stored_depth = 0.25f;
    static constexpr uint8_t stored_stencil = 0x11;

    VulkanHarness &harness;
    const char *name;
    int64_t direct_offset = -1;
    HW::Context registers{};
    HW::UserConfig user_config{};
    HW::Shader shaders{};
    std::optional<RenderContext> context;
    uint64_t indices = base + 0x100000; // each draw has its own: draws may share one copy of an address

    CorrectionDraws(VulkanHarness &owner, const char *test_name, uint32_t layers = 1)
        : harness(owner), name(test_name) {
      harness.EnsureRuntimeContext();
      void *mapped = reinterpret_cast<void *>(base);
      Require(name, "mapping",
              LibKernel::Memory::KernelAllocateDirectMemory(
                  0, LibKernel::Memory::KernelGetDirectMemorySize(), allocation_size, 0x200000, 0,
                  &direct_offset) == 0 &&
                  LibKernel::Memory::KernelMapDirectMemory(&mapped, allocation_size, 0x3, 0x10,
                                                           direct_offset, 0x200000) == 0 &&
                  mapped == reinterpret_cast<void *>(base),
              "draw allocation failed");
      std::memset(mapped, 0, allocation_size);
      std::fill_n(reinterpret_cast<float *>(depth_address), 0x40000 / sizeof(float), stored_depth);
      std::memset(reinterpret_cast<void *>(stencil_address), stored_stencil, 0x40000);
      static const std::vector<u32> vertex_code = [] {
        std::vector<u32> code;
        code.push_back(EncodeVop2(0x1b, 1, InlineU32(1), 5));
        code.push_back(EncodeVop1(0x06, 1, Vgpr(1)));
        code.push_back(EncodeVop2(0x16, 2, InlineU32(1), 5));
        code.push_back(EncodeVop2(0x1b, 2, InlineU32(1), 2));
        code.push_back(EncodeVop1(0x06, 2, Vgpr(2)));
        code.push_back(EncodeVop2(0x16, 3, InlineU32(2), 5));
        code.push_back(EncodeVop2(0x1b, 3, InlineU32(1), 3));
        code.push_back(EncodeVop1(0x06, 3, Vgpr(3)));
        AppendVMovLiteral(&code, 7, 0x3f000000u); // 0.5
        AppendVMovLiteral(&code, 8, 0xbf800000u); // -1
        code.push_back(EncodeVop2(0x08, 1, Vgpr(7), 1));
        code.push_back(EncodeVop2(0x03, 1, Vgpr(3), 1));
        code.push_back(EncodeVop2(0x03, 1, Vgpr(8), 1));
        code.push_back(EncodeVop2(0x03, 2, Vgpr(2), 2));
        code.push_back(EncodeVop2(0x03, 2, Vgpr(8), 2));
        AppendVMovU32(&code, 0, 0);
        AppendVMovLiteral(&code, 6, 0x3f800000u);
        code.push_back(EncodeExp0(0x0c, 0xf, false));
        code.push_back(EncodeExp1(1, 2, 0, 6));
        code.push_back(EncodeExp0(0x20, 0xf));
        code.push_back(EncodeExp1(1, 2, 0, 6));
        AppendEnd(&code);
        return code;
      }();
      static const std::vector<u32> pixel_code = [] {
        std::vector<u32> code;
        AppendVMovLiteral(&code, 0, 0x3f800000u);
        code.push_back(EncodeExp0(0x00, 0xf, true, false, true));
        code.push_back(EncodeExp1(0, 0, 0, 0));
        AppendEnd(&code);
        return code;
      }();
      static ShaderUserData vertex_user_data{};
      const auto vertex_address = reinterpret_cast<uint64_t>(vertex_code.data());
      const auto pixel_address = reinterpret_cast<uint64_t>(pixel_code.data());
      ShaderMapUserData(vertex_address,
                        {.type = Prospero::ShaderBinaryType::kGs, .user_data = &vertex_user_data,
                         .code_size_bytes = static_cast<u32>(vertex_code.size() * sizeof(u32))});
      ShaderMapUserData(pixel_address,
                        {.type = Prospero::ShaderBinaryType::kPs,
                         .code_size_bytes = static_cast<u32>(pixel_code.size() * sizeof(u32))});
      registers.SetViewportTransformControl(0x300);
      registers.SetViewportScaleOffset(0, extent / 2, extent / 2, extent / 2, extent / 2, 1, 0);
      registers.SetViewportZMax(0, 1);
      registers.SetScreenScissor(0, 0, extent, extent);
      registers.SetGenericScissor(0, 0, extent, extent, false);
      registers.SetViewportScissorTL(0, 0, 0, false);
      registers.SetViewportScissorBR(0, extent, extent);
      Scissor(0, 0, extent, extent);
      registers.SetRenderTargetMask(0xf);
      registers.SetShaderMask(0xf);
      registers.SetPsInControl(0x8000);
      registers.SetColorBase(0, {.addr = base});
      registers.SetColorInfo(0, {.format = Prospero::ChannelLayout::k8_8_8_8,
                                 .channel_type = Prospero::ChannelType::kUNorm,
                                 .channel_order = Prospero::ChannelOrder::kStandard});
      registers.SetColorAttrib2(0, {.height = extent - 1, .width = extent - 1});
      registers.SetColorAttrib3(0, {.tile_mode = Prospero::TileMode::kRenderTarget, .dimension = 1});
      registers.SetTargetOutputMode(0, 9);
      HW::DepthRenderTarget target{};
      target.z_info.format = Prospero::DepthFormat::kZ32F;
      target.stencil_info.format = Prospero::StencilFormat::k8UInt;
      target.stencil_info.htile_stencil_disabled = true;
      target.z_read_base_addr = target.z_write_base_addr = depth_address;
      target.stencil_read_base_addr = target.stencil_write_base_addr = stencil_address;
      target.size = {extent - 1, extent - 1, true};
      target.depth_view.slice_max = layers - 1;
      registers.SetDepthRenderTarget(target);
      user_config.SetPrimitiveType(Prospero::PrimitiveType::kTriStrip);
      shaders.SetEsShaderBase(vertex_address);
      shaders.SetPsShaderBase(pixel_address);
      context.emplace(harness.m_runtime_context);
      context->GetCommandScheduler().Begin(registers, user_config, shaders);
      context->MapMemory(base, allocation_size);
    }

    ~CorrectionDraws() {
      context->UnmapMemory(base, allocation_size);
      context->GetCommandScheduler().Finish();
      RequireVulkanSuccess(harness.m_device.waitIdle(), "vkDeviceWaitIdle");
      context.reset();
      Require(name, "release",
              LibKernel::Memory::KernelMunmap(base, allocation_size) == 0 &&
                  LibKernel::Memory::KernelReleaseDirectMemory(direct_offset, allocation_size) == 0,
              "draw allocation release failed");
    }

    void Scissor(int left, int top, int right, int bottom) {
      registers.SetWindowScissor(left, top, right, bottom, false);
    }

    template <typename T> void Draw(Prospero::IndexType type, std::initializer_list<T> values) {
      std::memcpy(reinterpret_cast<void *>(indices), values.begin(), values.size() * sizeof(T));
      RenderExecutorTestAccess::DrawIndex(
          context->GetRenderExecutor(), context->GetCommandScheduler().Current(),
          {.index_count = static_cast<uint32_t>(values.size()),
           .index_addr = reinterpret_cast<const void *>(indices),
           .instance_count = 1,
           .index_type_and_size = static_cast<uint32_t>(type)});
      indices += 0x10000;
    }

    std::vector<u32> Color() {
      RenderColorInfo color{};
      RenderExecutorTestAccess::ResolveRenderColorTarget(
          context->GetRenderExecutor(), context->GetCommandScheduler().Current(), color, 0);
      Require(name, "color target", static_cast<bool>(color.image_id), "no color target is bound");
      auto texels = harness.ReadCachedTexel(name, *context, color.image_id, {}, {extent, extent, 1});
      RenderExecutorTestAccess::ResetBindings(context->GetRenderExecutor());
      return texels;
    }

    // Depth as float bits, or stencil bytes.
    std::vector<u32> Depth(uint32_t layer = 0, bool stencil = false) {
      const auto control = registers.GetDepthControl();
      auto tests = control;
      tests.z_enable = tests.stencil_enable = true;
      registers.SetDepthControl(tests);
      RenderDepthInfo depth{};
      auto &scheduler = context->GetCommandScheduler();
      RenderExecutorTestAccess::ResolveRenderDepthTarget(context->GetRenderExecutor(),
                                                         scheduler.Current(), depth);
      registers.SetDepthControl(control);
      Require(name, "depth target", static_cast<bool>(depth.image_id), "no depth target is bound");
      if (!stencil) {
        auto texels = harness.ReadCachedTexel(name, *context, depth.image_id, {}, {extent, extent, 1},
                                              layer);
        RenderExecutorTestAccess::ResetBindings(context->GetRenderExecutor());
        return texels;
      }
      auto probe = harness.CreateHostBuffer(name, extent * extent,
                                            vk::BufferUsageFlagBits::eTransferDst, {});
      const vk::BufferImageCopy copy{0, 0, 0, {vk::ImageAspectFlagBits::eStencil, 0, layer, 1}, {},
                                     {extent, extent, 1}};
      scheduler.Current().EndRendering();
      context->GetTextureCache().GetImage(depth.image_id)
          .Download(std::span{&copy, 1}, probe.buffer, 0, probe.size);
      scheduler.Finish();
      RequireVulkanSuccess(harness.m_device.waitIdle(), "vkDeviceWaitIdle");
      const auto words = harness.ReadBuffer(name, probe, extent * extent / 4);
      harness.DestroyBuffer(&probe);
      RenderExecutorTestAccess::ResetBindings(context->GetRenderExecutor());
      std::vector<u32> texels(extent * extent);
      for (size_t i = 0; i < texels.size(); i++) texels[i] = (words[i / 4] >> (i % 4 * 8)) & 0xffu;
      return texels;
    }

    // texel(x, y) gives the value expected there.
    void Expect(const char *label, const std::vector<u32> &texels, auto &&texel) {
      uint32_t wrong = 0;
      for (uint32_t y = 0; y < extent; y++) {
        for (uint32_t x = 0; x < extent; x++) {
          const u32 expected = texel(x, y);
          if (texels[y * extent + x] != expected && wrong++ < 4) {
            std::printf("[gpu]     %s %s: (%u,%u) is %08x, expected %08x\n", name, label, x, y,
                        texels[y * extent + x], expected);
          }
        }
      }
      Require(name, label, wrong == 0, "the target does not hold the expected texels");
    }

    static bool FirstStrip(uint32_t x) { return x < 16; }
    static bool SecondStrip(uint32_t x) { return x >= 32 && x < 48; }
  };

  // A depth or stencil clear by register reaches the draw's scissor, on every layer of the view.
  void CheckScissoredDepthClear() {
    CorrectionDraws draws(*this, "ScissoredDepthClear", 2);
    const auto bits = [](float value) { return std::bit_cast<u32>(value); };
    const auto clear = [&](float depth, uint8_t stencil, std::array<int, 4> rect) {
      draws.registers.SetDepthClearValue(depth);
      draws.registers.SetStencilClearValue(stencil);
      draws.Scissor(rect[0], rect[1], rect[2], rect[3]);
      draws.Draw<uint16_t>(Prospero::IndexType::kIndex16, {0, 1, 2, 3});
    };
    const auto inside = [](std::array<int, 4> rect, uint32_t x, uint32_t y) {
      return int(x) >= rect[0] && int(y) >= rect[1] && int(x) < rect[2] && int(y) < rect[3];
    };
    constexpr std::array<int, 4> first{8, 16, 24, 40}, second{40, 0, 56, 8}, empty{30, 30, 30, 30};
    draws.registers.SetRenderTargetMask(0);
    draws.registers.SetRenderControl({.depth_clear_enable = true, .stencil_clear_enable = true});
    // In one pass: nothing reads the target in between.
    clear(0.75f, 0x5a, first);
    clear(0.5f, 0xc3, second);
    clear(1.0f, 0xff, empty);
    for (uint32_t layer = 0; layer < 2; layer++) {
      draws.Expect("scissored depth clears", draws.Depth(layer), [&](uint32_t x, uint32_t y) {
        return inside(first, x, y) ? bits(0.75f) : inside(second, x, y) ? bits(0.5f)
                                                 : bits(CorrectionDraws::stored_depth);
      });
      draws.Expect("scissored stencil clears", draws.Depth(layer, true), [&](uint32_t x, uint32_t y) {
        return inside(first, x, y) ? 0x5au : inside(second, x, y) ? 0xc3u
                                           : u32{CorrectionDraws::stored_stencil};
      });
    }
    clear(0.875f, 0x77, {0, 0, 64, 64});
    for (uint32_t layer = 0; layer < 2; layer++) {
      draws.Expect("whole depth clear", draws.Depth(layer), [&](uint32_t, uint32_t) { return bits(0.875f); });
      draws.Expect("whole stencil clear", draws.Depth(layer, true), [](uint32_t, uint32_t) { return 0x77u; });
    }
    std::printf("[gpu]     %-32s ok\n", draws.name);
  }

  // CB_COLOR_CONTROL.MODE=Disable: the draw writes its depth and no color, whatever the write mask.
  void CheckColorModeDisable() {
    CorrectionDraws draws(*this, "ColorModeDisable");
    draws.registers.SetDepthControl({.z_enable = true, .z_write_enable = true, .zfunc = 7});
    const auto first = [&] { draws.Draw<uint16_t>(Prospero::IndexType::kIndex16, {0, 1, 2, 3}); };
    const auto second = [&] { draws.Draw<uint16_t>(Prospero::IndexType::kIndex16, {4, 5, 6, 7}); };
    first();
    draws.registers.SetColorControl({.mode = 0});
    second();
    draws.registers.SetColorControl({.mode = 1});
    draws.Expect("color with writes off", draws.Color(), [](uint32_t x, uint32_t) {
      return CorrectionDraws::FirstStrip(x) ? 0xffffffffu : 0u;
    });
    draws.Expect("depth with color writes off", draws.Depth(), [](uint32_t x, uint32_t) {
      return CorrectionDraws::FirstStrip(x) || CorrectionDraws::SecondStrip(x)
                 ? 0u
                 : std::bit_cast<u32>(CorrectionDraws::stored_depth);
    });
    second();
    draws.Expect("color with writes on again", draws.Color(), [](uint32_t x, uint32_t) {
      return CorrectionDraws::FirstStrip(x) || CorrectionDraws::SecondStrip(x) ? 0xffffffffu : 0u;
    });
    // A depth-to-color copy in that mode still has its color target.
    draws.registers.SetColorControl({.mode = 0});
    draws.registers.SetDepthControl({});
    auto target = draws.registers.GetDepthRenderTarget();
    target.stencil_info = {};
    target.stencil_read_base_addr = target.stencil_write_base_addr = 0;
    draws.registers.SetDepthRenderTarget(target);
    draws.registers.SetColorBase(0, {.addr = CorrectionDraws::base + 0xc0000});
    draws.registers.SetColorInfo(0, {.format = Prospero::ChannelLayout::k32,
                                     .channel_type = Prospero::ChannelType::kFloat,
                                     .channel_order = Prospero::ChannelOrder::kStandard});
    draws.registers.SetRenderControl({.copy_depth_to_color = true});
    draws.user_config.SetPrimitiveType(Prospero::PrimitiveType::kRectList);
    RenderExecutorTestAccess::DrawAuto(draws.context->GetRenderExecutor(),
                                       draws.context->GetCommandScheduler().Current(),
                                       {.vertex_count = 3, .instance_count = 1});
    draws.registers.SetRenderControl({});
    draws.registers.SetColorControl({.mode = 1});
    draws.Expect("depth copied to color", draws.Color(), [](uint32_t x, uint32_t) {
      return CorrectionDraws::FirstStrip(x) || CorrectionDraws::SecondStrip(x)
                 ? 0u
                 : std::bit_cast<u32>(CorrectionDraws::stored_depth);
    });
    std::printf("[gpu]     %-32s ok\n", draws.name);
  }

  // A restart value of the game's own cuts strips; an index equal to the host's marker stays an index.
  void CheckCustomRestartIndex() {
    const auto check = [&](const char *name, uint32_t restart, auto &&draw) {
      CorrectionDraws draws(*this, name);
      draws.user_config.SetPrimitiveResetControl(1);
      draws.registers.SetPrimitiveResetIndex(restart);
      draw(draws);
      draws.Expect("two strips", draws.Color(), [](uint32_t x, uint32_t) {
        return CorrectionDraws::FirstStrip(x) || CorrectionDraws::SecondStrip(x) ? 0xffffffffu : 0u;
      });
      std::printf("[gpu]     %-32s ok\n", name);
    };
    using enum Prospero::IndexType;
    check("CustomRestart8", 0x10, [](auto &draws) {
      draws.template Draw<uint8_t>(kIndex8, {0, 1, 2, 3, 0x10, 4, 5, 6, 0xff});
    });
    check("CustomRestart16", 0x10, [](auto &draws) {
      draws.template Draw<uint16_t>(kIndex16, {0, 1, 2, 3, 0x10, 4, 5, 6, 0xffff});
    });
    check("CustomRestart32", 0x10, [](auto &draws) {
      draws.template Draw<uint32_t>(kIndex32, {0, 1, 2, 3, 0x10, 4, 5, 6, 0xffff});
    });
    check("NativeRestart16", 0xffff, [](auto &draws) {
      draws.template Draw<uint16_t>(kIndex16, {0, 1, 2, 3, 0xffff, 4, 5, 6, 7});
    });
  }

  // Shading rates stored in HTile are not read by the host: their encoding must not stop a draw.
  void CheckShadingRateEncoding() {
    CorrectionDraws draws(*this, "ShadingRateEncoding");
    draws.registers.SetDepthControl({.z_enable = true, .z_write_enable = true, .zfunc = 7});
    auto target = draws.registers.GetDepthRenderTarget();
    target.shading_rate_encoding = 1;
    draws.registers.SetDepthRenderTarget(target);
    draws.Draw<uint16_t>(Prospero::IndexType::kIndex16, {0, 1, 2, 3});
    target.shading_rate_encoding = 2;
    draws.registers.SetDepthRenderTarget(target);
    draws.Draw<uint16_t>(Prospero::IndexType::kIndex16, {4, 5, 6, 7});
    draws.Expect("color", draws.Color(), [](uint32_t x, uint32_t) {
      return CorrectionDraws::FirstStrip(x) || CorrectionDraws::SecondStrip(x) ? 0xffffffffu : 0u;
    });
    std::printf("[gpu]     %-32s ok\n", draws.name);
  }

