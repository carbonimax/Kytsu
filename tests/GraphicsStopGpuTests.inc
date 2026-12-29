  // A shader keeps reading one page by device address and nothing else touches it, so its buffer
  // looks idle: under memory pressure the cleanup may not take it, and over the critical level only
  // once no other buffer is left (adapted from upstream pull request 2819).
  void CheckBdaReadEviction() {
    constexpr const char *name = "BdaReadEviction";
    constexpr uint64_t page = BufferCache::CACHING_PAGESIZE;
    constexpr u32 reads = 400;    // well past the 160 frames of a pass under pressure
    constexpr u32 first_seen = 8; // the first reads fault, then the page is mapped
    constexpr uint64_t output_offset = 8 * page;
    constexpr uint64_t other_offset = 12 * page;
    constexpr uint64_t allocation_size = 16 * page;
    constexpr u32 read_offset = 4 * page;
    constexpr u32 pattern = 0x5ca1ab1eu;
    alignas(256) static const std::array<u32, 8> code{
        EncodeVop1(0x01, 0, 255), read_offset, EncodeVop1(0x01, 2, 6),
        EncodeFlat0(0x0c, 2), EncodeFlat1(1, 4, 0, 0),
        EncodeMubuf0(0x1c, 0, true, false), EncodeMubuf1(1, 0, 2), 0xbf810000u};
    ShaderMapUserData(reinterpret_cast<uint64_t>(code.data()),
                      {.type = Prospero::ShaderBinaryType::kCs, .code_size_bytes = sizeof(code)});
    EnsureRuntimeContext();
    int64_t direct = -1;
    void *mapped = nullptr;
    Require(name, "allocation",
            LibKernel::Memory::KernelAllocateDirectMemory(
                0, LibKernel::Memory::KernelGetDirectMemorySize(), allocation_size, page, 0,
                &direct) == 0 &&
                LibKernel::Memory::KernelMapDirectMemory(&mapped, allocation_size, 0x33, 0, direct,
                                                         page) == 0,
            "guest allocation failed");
    std::memset(mapped, 0, allocation_size);
    const auto base = reinterpret_cast<uint64_t>(mapped);
    const auto source = base + read_offset;
    const auto output = base + output_offset;
    const auto other = base + other_offset;
    *reinterpret_cast<u32 *>(source) = pattern;
    RenderContext context(m_runtime_context);
    auto &scheduler = context.GetCommandScheduler();
    auto &cache = context.GetBufferCache();
    HW::Context registers{};
    HW::UserConfig user_config{};
    HW::Shader shaders{};
    scheduler.Begin(registers, user_config, shaders);
    context.InitializeGpu(nullptr);
    context.MapMemory(base, allocation_size);
    const auto end_frame = [&] {
      context.RunGarbageCollector();
      scheduler.Finish();
    };
    constexpr auto never = std::numeric_limits<uint64_t>::max();
    BufferCacheTestAccess::SetGarbageCollectionThresholds(cache, 0, never);
    shaders.SetCsShader({.data_addr = reinterpret_cast<uint64_t>(code.data()),
                         .num_thread_x = 1, .num_thread_y = 1, .num_thread_z = 1,
                         .wave_size = 64, .user_sgpr = 7});
    const std::array<u32, 7> user_data{
        static_cast<u32>(output), static_cast<u32>(output >> 32u) | (4u << 16u), reads,
        0x00014004u, static_cast<u32>(base), static_cast<u32>(base >> 32u), 0};
    for (u32 i = 0; i < user_data.size(); ++i) {
      shaders.SetCsUserSgpr(i, user_data[i]);
    }
    for (u32 read = 0; read < reads; ++read) {
      shaders.SetCsUserSgpr(6, read);
      context.GetRenderExecutor().DispatchDirect(scheduler.Current(), 1, 1, 1, 0x41u, false);
      end_frame();
    }
    cache.ReadMemory(output, reads * sizeof(u32), false);
    std::vector<u32> values(reads);
    Require(name, "readback",
            LibKernel::Memory::TryReadBacking(output, values.data(), reads * sizeof(u32)),
            "the results could not be read back");
    for (u32 read = first_seen; read < reads; ++read) {
      Require(name, "address reads under pressure", values[read] == pattern,
              "read " + std::to_string(read) + " returned " + Hex(values[read]) +
                  ": the cleanup took a page that a shader keeps reading");
    }

    // Over the critical level: the other old buffers go first, then the address-read one.
    (void)cache.FindBuffer(other, page);
    for (u32 frame = 0; frame < 100; ++frame) { // too young under pressure, old enough when critical
      end_frame();
    }
    BufferCacheTestAccess::SetGarbageCollectionThresholds(cache, 0, 0);
    Require(name, "before the critical pass",
            cache.IsRegionRegistered(other, page) && cache.IsRegionRegistered(source, page),
            "a buffer was already gone");
    end_frame();
    Require(name, "first critical pass",
            !cache.IsRegionRegistered(other, page) && cache.IsRegionRegistered(source, page),
            "the address-read buffer did not outlive the others");
    for (u32 frame = 0; frame < 4; ++frame) {
      end_frame();
    }
    Require(name, "later critical passes", !cache.IsRegionRegistered(source, page),
            "the address-read buffer cannot be freed at all");
    context.UnmapMemory(base, allocation_size);
    scheduler.Finish();
    Require(name, "release",
            LibKernel::Memory::KernelMunmap(base, allocation_size) == 0 &&
                LibKernel::Memory::KernelReleaseDirectMemory(direct, allocation_size) == 0,
            "guest allocation release failed");
    std::printf("[gpu]     %-32s ok\n", name);
  }

  // COMPUTE_START_X/Y/Z: a dispatch runs the groups from the start to the packet's dimensions,
  // unless its initiator forces the start to zero. Each thread writes 1 + its position.
  void CheckDispatchStart() {
    constexpr const char *name = "DispatchStart";
    constexpr uint64_t size = 0x10000;
    constexpr u32 threads = 4, sentinel = 0xa5a5a5a5u;
    constexpr uint64_t args_offset = 0x8000;
    struct Case {
      const char *label;
      std::array<u32, 3> start, dimensions;
      u32 mode;
      std::array<u32, 3> first, end; // expected groups; X in threads
    };
    constexpr std::array cases{
        Case{"zero start", {0, 0, 0}, {3, 2, 2}, 0x41u, {0, 0, 0}, {12, 2, 2}},
        Case{"start in X", {1, 0, 0}, {3, 1, 1}, 0x41u, {4, 0, 0}, {12, 1, 1}},
        Case{"start in X, Y and Z", {1, 1, 1}, {3, 2, 2}, 0x41u, {4, 1, 1}, {12, 2, 2}},
        Case{"start forced to zero", {1, 1, 1}, {3, 2, 2}, 0x45u, {0, 0, 0}, {12, 2, 2}},
        Case{"thread dimensions", {1, 0, 0}, {11, 1, 1}, 0x61u, {4, 0, 0}, {11, 1, 1}},
        Case{"empty range", {3, 0, 0}, {3, 1, 1}, 0x41u, {0, 0, 0}, {0, 0, 0}},
        Case{"start past the end", {0, 5, 0}, {3, 2, 1}, 0x41u, {0, 0, 0}, {0, 0, 0}},
    };
    alignas(256) static const auto code = [] {
      std::vector<u32> words;
      AppendVop3(&words, 0x346u, 1, 4, InlineU32(2), Vgpr(0)); // x thread
      AppendVop3(&words, 0x346u, 1, 5, InlineU32(4), Vgpr(1)); // 16 per y group
      AppendVop3(&words, 0x346u, 1, 6, InlineU32(5), Vgpr(1)); // 32 per z group
      words.push_back(EncodeVop2(0x25u, 2, InlineU32(1), 1));
      words.push_back(EncodeVop2(0x1au, 1, InlineU32(2), 1));
      words.push_back(EncodeMubuf0(0x1cu));
      words.push_back(EncodeMubuf1(2, 0, 1));
      AppendEnd(&words);
      return words;
    }();
    ShaderMapUserData(reinterpret_cast<uint64_t>(code.data()),
                      {.type = Prospero::ShaderBinaryType::kCs,
                       .code_size_bytes = static_cast<u32>(code.size() * sizeof(u32))});
    EnsureRuntimeContext();
    int64_t direct = -1;
    void *mapped = nullptr;
    Require(name, "allocation",
            LibKernel::Memory::KernelAllocateDirectMemory(
                0, LibKernel::Memory::KernelGetDirectMemorySize(), size, size, 0, &direct) == 0 &&
                LibKernel::Memory::KernelMapDirectMemory(&mapped, size, 0x33, 0, direct, size) == 0,
            "guest allocation failed");
    const auto base = reinterpret_cast<uint64_t>(mapped);
    const auto args = base + args_offset;
    RenderContext context(m_runtime_context);
    context.InitializeGpu(nullptr);
    LibKernel::Memory::InstallGpuResources(&context);
    context.GetGpu().SendCommandSync([&] {
      CommandProcessor processor(context, 0);
      processor.BufferInit();
      context.MapMemory(base, size);
      auto &cache = context.GetBufferCache();
      auto &shaders = processor.GetShCtx();
      shaders.SetCsShader({.data_addr = reinterpret_cast<uint64_t>(code.data()),
                           .num_thread_x = threads, .num_thread_y = 1, .num_thread_z = 1,
                           .wave_size = 64, .user_sgpr = 4,
                           .tgid_x_en = true, .tgid_y_en = true, .tgid_z_en = true});
      ShaderBufferResource output{};
      output.UpdateAddress48(base);
      output.fields[2] = 64 * sizeof(u32);
      output.fields[3] = DstSel(4, 5, 6, 7) |
                         (static_cast<u32>(Prospero::BufferFormat::k32UInt) << 12u);
      for (u32 i = 0; i < 4; ++i) {
        shaders.SetCsUserSgpr(i, output.fields[i]);
      }
      for (const auto &test : cases) {
        for (const bool indirect : {false, true}) {
          cache.FillBuffer(base, 64 * sizeof(u32), sentinel, false);
          for (u32 i = 0; i < 3; ++i) {
            // Written by the GPU: the CPU copy of the arguments is stale.
            cache.FillBuffer(args + i * sizeof(u32), sizeof(u32), test.dimensions[i], false);
          }
          processor.SetDispatchIndirectArgsBaseAddress(base);
          std::vector<u32> packet{KYTY_PM4(5, Pm4::IT_SET_SH_REG, 0), Pm4::COMPUTE_START_X,
                                  test.start[0], test.start[1], test.start[2]};
          if (indirect) {
            packet.insert(packet.end(), {KYTY_PM4(3, Pm4::IT_DISPATCH_INDIRECT, 0),
                                         static_cast<u32>(args_offset), test.mode});
          } else {
            packet.insert(packet.end(),
                          {KYTY_PM4(5, Pm4::IT_DISPATCH_DIRECT, 0), test.dimensions[0],
                           test.dimensions[1], test.dimensions[2], test.mode});
          }
          Pm4Execution execution;
          Require(name, test.label,
                  processor.Process(execution, packet) == Pm4ProcessResult::Complete,
                  "the dispatch packet was not consumed");
          cache.ReadMemory(base, 64 * sizeof(u32));
          std::array<u32, 64> actual{};
          Require(name, "readback",
                  LibKernel::Memory::TryReadBacking(base, actual.data(), sizeof(actual)),
                  "the results could not be read back");
          for (u32 i = 0; i < actual.size(); ++i) {
            const u32 x = i % 16, y = i / 16 % 2, z = i / 32;
            const bool ran = x >= test.first[0] && x < test.end[0] && y >= test.first[1] &&
                             y < test.end[1] && z >= test.first[2] && z < test.end[2];
            Require(name, test.label, actual[i] == (ran ? i + 1 : sentinel),
                    std::string(indirect ? "indirect" : "direct") + " thread " +
                        std::to_string(i) + (ran ? " did not run" : " should not run") + ", got " +
                        Hex(actual[i]));
          }
        }
      }
      context.UnmapMemory(base, size);
      context.GetCommandScheduler().Finish();
    });
    LibKernel::Memory::InstallGpuResources(nullptr);
    context.ShutdownGpu();
    Require(name, "release",
            LibKernel::Memory::KernelMunmap(base, size) == 0 &&
                LibKernel::Memory::KernelReleaseDirectMemory(direct, size) == 0,
            "guest allocation release failed");
    std::printf("[gpu]     %-32s ok\n", name);
  }
