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
