// Table driven GPU checks of single RDNA2 instructions. Every row of a table is one lane: its source
// words and the initial destination words are read from the storage buffer, so nothing folds at
// translation time. The expected words come from CPU code written from AMD's RDNA2 ISA guide.
struct LaneTable {
  static constexpr u32 Lanes = 64;
  // Lanes 3, 18, 40 and 63 are disabled while the instructions under test run.
  static constexpr uint64_t Exec = 0x7ffffefffffbfff7ull;
  static constexpr u32 FirstSource = 1;
  static constexpr u32 FirstDest = 20;

  const char *name = "";
  std::vector<ShaderOpcode> opcodes;
  std::vector<std::vector<u32>> rows; // The sources, then the initial destinations.
  u32 sources = 0;
  u32 float_mode = 0xf0; // Keep every denormal, round to nearest even. F64 also runs in 0xc0.
  // Emits the instructions with EXEC = Exec, then (optional) code with every lane enabled.
  std::function<void(std::vector<u32> *)> emit;
  std::function<void(std::vector<u32> *)> after;
  // Updates the destinations of one lane.
  std::function<void(const u32 *source, u32 *dest, bool active, u32 lane)> reference;
  // Optional changes to the finished test.
  std::function<void(TestCase *)> finish;
};

void AppendSetExec(std::vector<u32> *code, uint64_t mask) {
  AppendSMovLiteral(code, 126, static_cast<u32>(mask));
  AppendSMovLiteral(code, 127, static_cast<u32>(mask >> 32u));
}

// v31 = (lane + dword_offset) * 4
void AppendLaneAddress(std::vector<u32> *code, u32 dword_offset) {
  AppendVMovU32(code, 31, dword_offset);
  code->push_back(EncodeVop2(0x25, 31, Vgpr(0), 31));
  code->push_back(EncodeVop2(0x1a, 31, InlineU32(2), 31));
}

TestCase MakeLaneTable(const LaneTable &table) {
  using O = ShaderOpcode;
  constexpr u32 lanes = LaneTable::Lanes;
  TestCase test;
  test.name = table.name;
  const auto words = static_cast<u32>(table.rows.front().size());
  const u32 dests = words - table.sources;
  Require(test.name, "table", table.sources <= 18 && dests <= 10, "too many words in a row");
  // Every row runs on an enabled lane; the disabled ones repeat the first row.
  std::vector<const std::vector<u32> *> placed;
  for (const auto &row : table.rows) {
    Require(test.name, "table", row.size() == words, "the rows differ in size");
    while (((LaneTable::Exec >> (placed.size() % lanes)) & 1u) == 0) {
      placed.push_back(&table.rows.front());
    }
    placed.push_back(&row);
  }
  while (placed.size() % lanes != 0) {
    placed.push_back(&table.rows.front());
  }
  const auto passes = static_cast<u32>(placed.size()) / lanes;
  test.initial.resize(size_t{passes} * words * lanes);
  for (u32 row = 0; row < placed.size(); ++row) {
    for (u32 word = 0; word < words; ++word) {
      test.initial[(row / lanes * words + word) * lanes + row % lanes] = (*placed[row])[word];
    }
  }
  test.expected = test.initial;
  auto &code = test.code;
  for (u32 pass = 0; pass < passes; ++pass) {
    const auto reg = [&](u32 word) {
      return word < table.sources ? LaneTable::FirstSource + word
                                  : LaneTable::FirstDest + word - table.sources;
    };
    for (u32 word = 0; word < words; ++word) {
      AppendLaneAddress(&code, (pass * words + word) * lanes);
      AppendBufferLoadDword(&code, reg(word), 31);
    }
    AppendSetExec(&code, LaneTable::Exec);
    table.emit(&code);
    AppendSetExec(&code, ~uint64_t{0});
    if (table.after) {
      table.after(&code);
    }
    for (u32 word = table.sources; word < words; ++word) {
      AppendLaneAddress(&code, (pass * words + word) * lanes);
      AppendBufferStoreDword(&code, reg(word), 31);
    }
    for (u32 lane = 0; lane < lanes; ++lane) {
      auto row = *placed[pass * lanes + lane];
      table.reference(row.data(), row.data() + table.sources,
                      ((LaneTable::Exec >> lane) & 1u) != 0, lane);
      for (u32 word = table.sources; word < words; ++word) {
        test.expected[(pass * words + word) * lanes + lane] = row[word];
      }
    }
  }
  AppendEnd(&code);
  test.opcodes = table.opcodes;
  test.opcodes.insert(test.opcodes.end(),
                      {O::S_MOV_B32, O::V_MOV_B32, O::V_ADD_NC_U32, O::V_LSHLREV_B32,
                       O::BUFFER_LOAD_DWORD, O::BUFFER_STORE_DWORD, O::S_ENDPGM});
  test.compute_info.threads_num[0] = lanes;
  test.compute_info.threads_num[1] = test.compute_info.threads_num[2] = 1;
  test.compute_info.thread_ids_num = 1;
  test.compute_info.wave_size = 64;
  test.compute_info.float_mode = table.float_mode;
  test.has_compute_info = true;
  if (table.finish) {
    table.finish(&test);
  }
  return test;
}

double HalfValue(u32 bits) {
  const auto exponent = static_cast<int>((bits >> 10u) & 0x1fu);
  const auto mantissa = static_cast<double>(bits & 0x3ffu);
  const double sign = (bits & 0x8000u) != 0 ? -1.0 : 1.0;
  if (exponent == 31) {
    return mantissa != 0 ? std::numeric_limits<double>::quiet_NaN()
                         : sign * std::numeric_limits<double>::infinity();
  }
  return sign * (exponent == 0 ? std::ldexp(mantissa, -24)
                               : std::ldexp(mantissa + 1024.0, exponent - 25));
}

// Zeros, denormals, one and its neighbour, the largest values, infinities, quiet and signaling NaNs.
constexpr u32 HalfEdges[] = {0x0000, 0x8000, 0x0001, 0x8001, 0x03ff, 0x0400, 0x3800, 0x3c00, 0xbc00,
                             0x3c01, 0x4200, 0x7bff, 0xfbff, 0x7c00, 0xfc00, 0x7e00, 0xfe01, 0x7c01};
constexpr uint64_t DoubleEdges[] = {
    0x0000000000000000ull, 0x8000000000000000ull, 0x0000000000000001ull, 0x8000000100000000ull,
    0x000fffffffffffffull, 0x0010000000000000ull, 0x3ff0000000000000ull, 0xc00921fb54442d18ull,
    0x7fefffffffffffffull, 0xffefffffffffffffull, 0x7ff0000000000000ull, 0xfff0000000000000ull,
    0x7ff8000000000000ull, 0xfff8000000000001ull, 0x7ff0000000000001ull, 0xfff4000000000000ull};

// Rounds to the nearest half, ties to even.
u32 HalfBits(double value) {
  const u32 sign = std::signbit(value) ? 0x8000u : 0u;
  const double magnitude = std::fabs(value);
  if (magnitude == 0 || std::isinf(magnitude)) {
    return sign | (magnitude == 0 ? 0u : 0x7c00u);
  }
  const int exponent = std::max(std::ilogb(magnitude), -14);
  const auto mantissa = static_cast<int>(std::nearbyint(std::ldexp(magnitude, 10 - exponent)));
  return sign | static_cast<u32>(std::min((std::min(exponent, 16) + 14) * 1024 + mantissa, 0x7c00));
}

// The sixteen float compares in opcode order: F LT EQ LE GT LG GE O U NGE NLG NGT NLE NEQ NLT TRU.
bool FloatCompareResult(u32 op, double a, double b) {
  const bool unordered = std::isnan(a) || std::isnan(b);
  const auto ordered = [&](u32 index) { // Bit 0: less, bit 1: equal, bit 2: greater.
    return !unordered && ((a < b && (index & 1u) != 0) || (a == b && (index & 2u) != 0) ||
                          (a > b && (index & 4u) != 0));
  };
  return (op & 8u) == 0 ? ordered(op & 7u) : !ordered(~op & 7u);
}

// v_cmp writes VCC (VOPC) or an SGPR pair (VOP3); v_cmpx writes only EXEC, never VCC.
// dest[0]: VOPC result, dest[1]: VOP3 result, dest[2]: VCC after a VOPC v_cmpx.
constexpr uint64_t CompareVcc = 0x33cc55aa0ff0c3a5ull;

TestCase VectorCompareTable(const char *name, u32 opcode, ShaderOpcode decoded, bool cmpx,
                            std::vector<std::vector<u32>> rows, u32 source_words,
                            std::function<bool(const u32 *a, const u32 *b)> compare,
                            bool sdwa_words = false) {
  using O = ShaderOpcode;
  LaneTable table;
  table.name = name;
  table.opcodes = {decoded, O::V_CNDMASK_B32};
  for (auto &row : rows) {
    row.insert(row.end(), {0xdeadbeefu, 0xdeadbeefu, 0xdeadbeefu, 0xdeadbeefu});
  }
  table.rows = std::move(rows);
  const u32 b_offset = static_cast<u32>(table.rows.front().size()) - 4u - source_words;
  table.sources = source_words + b_offset;
  table.float_mode = b_offset == 2 ? 0xc0 : 0xf0;
  const u32 a = LaneTable::FirstSource, b = LaneTable::FirstSource + b_offset;
  const u32 out = LaneTable::FirstDest;
  table.emit = [=](std::vector<u32> *code) {
    AppendSMovLiteral(code, 106, static_cast<u32>(CompareVcc));
    AppendSMovLiteral(code, 107, static_cast<u32>(CompareVcc >> 32u));
    const auto run = [&](u32 slot, const std::vector<u32> &words) {
      code->insert(code->end(), words.begin(), words.end());
      if (cmpx) {
        code->push_back(EncodeVop1(0x01, out + slot, InlineU32(1)));
        AppendSetExec(code, LaneTable::Exec);
      }
    };
    run(0, {EncodeVopc(opcode, Vgpr(a), b)});
    if (!cmpx) { // Keep the VOPC result: the next form writes s[20:21], the SDWA one s[22:23].
      code->push_back(EncodeSop1(0x04, 24, 106));
    }
    run(1, {EncodeVop3Word0(opcode, cmpx ? 126 : 20), EncodeVop3Word1(Vgpr(a), Vgpr(b))});
    if (sdwa_words) { // src0 = its high word, src1 = its low word.
      run(3, {EncodeVopc(opcode, 249, b), EncodeVopcSdwa(a, 22, cmpx ? 0 : 1, 5, 4)});
    }
  };
  table.after = [=](std::vector<u32> *code) {
    if (!cmpx) {
      AppendVop3(code, 0x101, out, InlineU32(0), InlineU32(1), 24);
      AppendVop3(code, 0x101, out + 1, InlineU32(0), InlineU32(1), 20);
      if (sdwa_words) {
        AppendVop3(code, 0x101, out + 3, InlineU32(0), InlineU32(1), 22);
      }
    }
    code->push_back(EncodeVop2(0x01, out + 2, InlineU32(0), LaneTable::FirstDest + 4));
  };
  // v24 = 1 feeds the VCC readback; it is set before EXEC narrows.
  const auto emit = table.emit;
  table.emit = [=](std::vector<u32> *code) {
    AppendSetExec(code, ~uint64_t{0});
    AppendVMovU32(code, LaneTable::FirstDest + 4, 1);
    AppendSetExec(code, LaneTable::Exec);
    emit(code);
  };
  table.reference = [=](const u32 *source, u32 *dest, bool active, u32 lane) {
    const bool result = active && compare(source, source + b_offset);
    const auto set = [&](u32 slot, bool value) {
      // A v_cmpx marks only the lanes it leaves enabled; a v_cmp clears the disabled ones.
      if (!cmpx) {
        dest[slot] = value;
      } else if (value) {
        dest[slot] = 1u;
      }
    };
    set(0, result);
    set(1, result);
    dest[2] = cmpx ? static_cast<u32>((CompareVcc >> lane) & 1u) : u32{result};
    if (sdwa_words) {
      const u32 high = source[0] >> 16u, low = source[b_offset] & 0xffffu;
      set(3, active && compare(&high, &low));
    }
  };
  return MakeLaneTable(table);
}

std::vector<TestCase> Rdna2CompareCases() {
  using O = ShaderOpcode;
  std::vector<TestCase> tests;
  const auto half = [](const u32 *word) { return HalfValue(*word & 0xffffu); };

  // F16: every pair of edges, with unrelated high halves.
  std::vector<std::vector<u32>> half_rows;
  for (size_t i = 0; i < std::size(HalfEdges); ++i) {
    for (size_t j = 0; j < std::size(HalfEdges); ++j) {
      const u32 other = HalfEdges[(i * 5 + j) % std::size(HalfEdges)];
      half_rows.push_back({(other << 16u) | HalfEdges[i], 0x3e000000u | HalfEdges[j]});
    }
  }
  struct HalfForm {
    const char *name;
    u32 opcode;
    O decoded;
    bool cmpx;
  };
  static constexpr HalfForm half_forms[] = {
      {"Rdna2CmpFF16", 0xc8, O::V_CMP_F_F16, false},
      {"Rdna2CmpOF16", 0xcf, O::V_CMP_O_F16, false},
      {"Rdna2CmpNlgF16", 0xea, O::V_CMP_NLG_F16, false},
      {"Rdna2CmpTruF16", 0xef, O::V_CMP_TRU_F16, false},
      {"Rdna2CmpxFF16", 0xd8, O::V_CMPX_F_F16, true},
      {"Rdna2CmpxLgF16", 0xdd, O::V_CMPX_LG_F16, true},
      {"Rdna2CmpxOF16", 0xdf, O::V_CMPX_O_F16, true},
      {"Rdna2CmpxUF16", 0xf8, O::V_CMPX_U_F16, true},
      {"Rdna2CmpxNlgF16", 0xfa, O::V_CMPX_NLG_F16, true},
      {"Rdna2CmpxTruF16", 0xff, O::V_CMPX_TRU_F16, true}};
  for (const auto &form : half_forms) {
    // 0xc8-0xcf and 0xd8-0xdf hold the first eight compares, 0xe8-0xef and 0xf8-0xff the others.
    const u32 op = (form.opcode & 7u) | ((form.opcode & 0x20u) != 0 ? 8u : 0u);
    tests.push_back(VectorCompareTable(
        form.name, form.opcode, form.decoded, form.cmpx, half_rows, 1,
        [=](const u32 *a, const u32 *b) { return FloatCompareResult(op, half(a), half(b)); }, true));
  }

  const std::vector<std::vector<u32>> words = {
      {0, 0},           {0, 1},           {1, 0},           {0x7fffffffu, 0x80000000u},
      {0xffffffffu, 0}, {0x3f800000u, 0x3f800000u}, {0x7fc00000u, 0}, {0x80000000u, 0x7fffffffu}};
  tests.push_back(VectorCompareTable("Rdna2CmpxFF32", 0x10, O::V_CMPX_F_F32, true, words, 1,
                                     [](const u32 *, const u32 *) { return false; }));
  tests.push_back(VectorCompareTable("Rdna2CmpxFI32", 0x90, O::V_CMPX_F_I32, true, words, 1,
                                     [](const u32 *, const u32 *) { return false; }));
  tests.push_back(VectorCompareTable("Rdna2CmpxTU32", 0xd7, O::V_CMPX_T_U32, true, words, 1,
                                     [](const u32 *, const u32 *) { return true; }));
  std::vector<std::vector<u32>> shorts;
  for (u32 a : {0u, 1u, 0x7fffu, 0x8000u, 0xffffu}) {
    for (u32 b : {0u, 1u, 0x7fffu, 0x8000u, 0xffffu}) {
      shorts.push_back({(~a << 16u) | a, (a << 16u) | b});
    }
  }
  tests.push_back(VectorCompareTable(
      "Rdna2CmpxLeU16", 0xbb, O::V_CMPX_LE_U16, true, shorts, 1,
      [](const u32 *a, const u32 *b) { return (*a & 0xffffu) <= (*b & 0xffffu); }, true));

  // Every F64 class against each mask bit alone, its complement and unused mask bits.
  std::vector<std::vector<u32>> classes;
  for (const auto value : DoubleEdges) {
    for (u32 bit = 0; bit < 10; ++bit) {
      for (u32 mask : {1u << bit, 0x3ffu & ~(1u << bit), 0xfffffc00u}) {
        if (mask != 0xfffffc00u || bit == 0) {
          classes.push_back({static_cast<u32>(value), static_cast<u32>(value >> 32u), mask});
        }
      }
    }
  }
  const auto class_of = [](const u32 *a, const u32 *mask) {
    const auto bits = a[0] | (uint64_t{a[1]} << 32u);
    const bool negative = (bits >> 63u) != 0;
    const auto exponent = (bits >> 52u) & 0x7ffu;
    const auto mantissa = bits & 0xfffffffffffffull;
    u32 bit = 0;
    if (exponent == 0x7ffu && mantissa != 0) {
      bit = (mantissa >> 51u) != 0 ? 1 : 0;
    } else if (exponent == 0x7ffu) {
      bit = negative ? 2 : 9;
    } else if (exponent != 0) {
      bit = negative ? 3 : 8;
    } else if (mantissa != 0) {
      bit = negative ? 4 : 7;
    } else {
      bit = negative ? 5 : 6;
    }
    return ((*mask >> bit) & 1u) != 0;
  };
  tests.push_back(VectorCompareTable("Rdna2CmpClassF64", 0xa8, O::V_CMP_CLASS_F64, false, classes,
                                     1, class_of));
  tests.push_back(VectorCompareTable("Rdna2CmpxClassF64", 0xb8, O::V_CMPX_CLASS_F64, true, classes,
                                     1, class_of));

  // Source forms of v_cmp_class_f64: |x| then -|x|, an inline and a literal (the high word) f64.
  LaneTable sources;
  sources.name = "Rdna2CmpClassF64Sources";
  sources.opcodes = {O::V_CMP_CLASS_F64, O::V_CNDMASK_B32};
  sources.sources = 3;
  sources.float_mode = 0xc0;
  for (auto row : classes) {
    row.insert(row.end(), {7, 7, 7, 7});
    sources.rows.push_back(std::move(row));
  }
  sources.emit = [](std::vector<u32> *code) {
    AppendVop3(code, 0xa8, 20, Vgpr(1), Vgpr(3), 0, 1);
    AppendVop3(code, 0xa8, 22, Vgpr(1), Vgpr(3), 0, 1, 0, false, 0, 1);
    AppendVop3(code, 0xa8, 24, 243, Vgpr(3)); // -1.0
    AppendVop3(code, 0xa8, 26, 255, Vgpr(3));
    code->push_back(0x00080000u); // A denormal: the literal is the high word.
  };
  sources.after = [](std::vector<u32> *code) {
    for (u32 i = 0; i < 4; ++i) {
      AppendVop3(code, 0x101, LaneTable::FirstDest + i, InlineU32(0), InlineU32(1), 20 + i * 2);
    }
  };
  sources.reference = [class_of](const u32 *source, u32 *dest, bool active, u32) {
    const u32 values[4][2] = {{source[0], source[1] & 0x7fffffffu},
                              {source[0], source[1] | 0x80000000u},
                              {0, 0xbff00000u},
                              {0, 0x00080000u}};
    for (u32 i = 0; i < 4; ++i) {
      dest[i] = active && class_of(values[i], source + 2);
    }
  };
  tests.push_back(MakeLaneTable(sources));
  return tests;
}

// Typed D16 loads pack two components per VGPR and keep the half an odd count leaves unused; stores
// write the whole format, with zero for the components the opcode does not supply.
std::vector<TestCase> Rdna2TypedD16Cases() {
  using F = Prospero::BufferFormat;
  using O = ShaderOpcode;
  struct Format {
    const char *name;
    F format;
    std::array<u32, 4> memory; // The words a load reads.
    std::array<u32, 4> loaded; // The halves it produces.
    std::array<u32, 4> halves; // The halves a store takes.
    std::array<u32, 4> stored; // The components they become.
    u32 bits;
  };
  static constexpr Format formats[] = {
      // 0x3f001002 lies between two halves, nearer to 0x3801; 0x33800000 is the smallest denormal.
      {"Float32", F::k32_32_32_32Float, {0x3f800000u, 0x3f001002u, 0x80000000u, 0x33800000u},
       {0x3c00, 0x3801, 0x8000, 0x0001}, {0x3c00, 0x8000, 0x0001, 0xfc00},
       {0x3f800000u, 0x80000000u, 0x33800000u, 0xff800000u}, 32},
      {"Float16", F::k16_16_16_16Float, {0x80003c00u, 0xfc000001u}, {0x3c00, 0x8000, 0x0001, 0xfc00},
       {0x7bff, 0x7d01, 0x8001, 0x7c00}, {0x7bff, 0x7d01, 0x8001, 0x7c00}, 16},
      {"Unorm8", F::k8_8_8_8UNorm, {0xff0080ffu}, {0x3c00, 0x3804, 0x0000, 0x3c00},
       {0x3c00, 0x3800, 0xbc00, 0x7e00}, {0xff, 0x80, 0x00, 0x00}, 8},
      {"Uint32", F::k32_32_32_32UInt, {0x10000u, 7u, 0xffffu, 0x80000000u},
       {0xffff, 0x0007, 0xffff, 0xffff}, {0xffff, 0x0001, 0x8000, 0x7fff},
       {0xffffu, 1u, 0x8000u, 0x7fffu}, 32},
      {"Sint32", F::k32_32_32_32SInt, {0xffff7fffu, 0x8000u, 0xffffffffu, 5u},
       {0x8000, 0x7fff, 0xffff, 0x0005}, {0xffff, 0x0001, 0x8000, 0x7fff},
       {0xffffffffu, 1u, 0xffff8000u, 0x7fffu}, 32}};
  static constexpr O loads[] = {O::TBUFFER_LOAD_FORMAT_D16_X, O::TBUFFER_LOAD_FORMAT_D16_XY,
                                O::TBUFFER_LOAD_FORMAT_D16_XYZ, O::TBUFFER_LOAD_FORMAT_D16_XYZW};
  static constexpr O stores[] = {O::TBUFFER_STORE_FORMAT_D16_X, O::TBUFFER_STORE_FORMAT_D16_XY,
                                 O::TBUFFER_STORE_FORMAT_D16_XYZ, O::TBUFFER_STORE_FORMAT_D16_XYZW};
  static constexpr const char *channels[] = {"X", "Xy", "Xyz", "Xyzw"};
  // v[0:1] sits before the data, words 0-3 of the buffer hold the memory, words 4-6 the results.
  static constexpr std::array<u32, 3> registers = {0xabcd1234u, 0xbeef5678u, 0xcafef00du};
  std::vector<TestCase> tests;
  for (const auto &format : formats) {
    const u32 encoded = BufferFormat(format.format);
    for (u32 count = 1; count <= 4; ++count) {
      for (const bool active : {true, false}) {
        if (!active && &format != &formats[0]) {
          continue;
        }
        for (const bool store : {false, true}) {
          TestCase test;
          static std::deque<std::string> names;
          test.name = names
                          .emplace_back(std::string("Rdna2Typed") + (store ? "Store" : "Load") +
                                        "D16" + channels[count - 1] + format.name +
                                        (active ? "" : "Inactive"))
                          .c_str();
          auto &code = test.code;
          auto values = registers;
          if (store) {
            values[0] = format.halves[0] | (format.halves[1] << 16u);
            values[1] = format.halves[2] | (format.halves[3] << 16u);
          }
          for (u32 i = 0; i < 3; ++i) {
            AppendVMovLiteral(&code, 16 + i, values[i]);
          }
          AppendVMovU32(&code, 20, 0);
          if (!active) {
            code.push_back(EncodeSop1(0x04, 126, InlineU32(0)));
          }
          const u32 opcode = (store ? 0x0bu : 0x07u) + count;
          code.push_back(EncodeMtbuf0(opcode, encoded & 0xfu, encoded >> 4u));
          code.push_back(EncodeMtbuf1(opcode, 16, 0, 20));
          if (!active) {
            code.push_back(EncodeSMovB32(126, InlineU32(1)));
            code.push_back(EncodeSMovB32(127, InlineU32(0)));
          }
          for (u32 i = 0; i < 3; ++i) {
            AppendStoreVgpr(&code, 16 + i, 4 + i);
          }
          AppendEnd(&code);
          test.initial.assign(format.memory.begin(), format.memory.end());
          if (store) {
            test.initial.assign(4, 0xdeadbeefu);
          }
          test.initial.resize(8, 0x5a5a5a5au);
          test.expected = test.initial;
          if (active && store) {
            const u32 words = 4 * format.bits / 32;
            std::fill_n(test.expected.begin(), words, 0u);
            for (u32 i = 0; i < count; ++i) {
              test.expected[i * format.bits / 32] |= format.stored[i] << (i * format.bits % 32);
            }
          } else if (active) {
            for (u32 i = 0; i < count; ++i) {
              const u32 shift = i % 2 * 16;
              values[i / 2] = (values[i / 2] & ~(0xffffu << shift)) | (format.loaded[i] << shift);
            }
          }
          std::copy_n(values.begin(), 3, test.expected.begin() + 4);
          test.opcodes = {O::V_MOV_B32, store ? stores[count - 1] : loads[count - 1],
                          O::BUFFER_STORE_DWORD, O::S_ENDPGM};
          tests.push_back(std::move(test));
        }
      }
    }
  }
  return tests;
}

// Byte loads into one half of a VGPR and stores from its high half, through scratch and global memory.
std::vector<TestCase> Rdna2FlatD16Cases() {
  using O = ShaderOpcode;
  constexpr uint64_t GuestBase = 0x0000000110000000ull;
  const auto merge = [](u32 old, u32 value, bool high) {
    return high ? (old & 0xffffu) | (value << 16u) : (old & 0xffff0000u) | (value & 0xffffu);
  };
  std::vector<TestCase> tests;
  LaneTable load;
  load.name = "Rdna2FlatLoadByteD16";
  load.opcodes = {O::FLAT_LOAD_UBYTE_D16, O::FLAT_LOAD_UBYTE_D16_HI, O::FLAT_LOAD_SBYTE_D16,
                  O::FLAT_LOAD_SBYTE_D16_HI, O::FLAT_STORE_DWORD};
  load.sources = 2;
  for (const u32 word : {0x807f01ffu, 0x00fe8000u, 0x12345678u}) {
    for (u32 offset = 0; offset < 4; ++offset) {
      load.rows.push_back({word, offset, 0xaaaa5555u, 0xaaaa5555u, 0xaaaa5555u, 0xaaaa5555u,
                           0x12345678u, 0x12345678u, 0x12345678u, 0x12345678u});
    }
  }
  load.emit = [](std::vector<u32> *code) {
    // v[10:11] = the guest address of this lane's first source word, plus the byte offset.
    code->push_back(EncodeVop2(0x1a, 10, InlineU32(2), 0));
    AppendVMovLiteral(code, 11, static_cast<u32>(GuestBase));
    code->push_back(EncodeVop2(0x25, 10, Vgpr(11), 10));
    code->push_back(EncodeVop2(0x25, 10, Vgpr(2), 10));
    AppendVMovLiteral(code, 11, static_cast<u32>(GuestBase >> 32u));
    AppendVMovU32(code, 12, 0);
    code->insert(code->end(), {EncodeFlat0(0x1c, 1, 4), EncodeFlat1(0, 0x7d, 1, 12)});
    for (u32 i = 0; i < 4; ++i) {
      code->insert(code->end(), {EncodeFlat0(0x20 + i, 1, 4), EncodeFlat1(20 + i, 0x7d, 0, 2)});
      code->insert(code->end(), {EncodeFlat0(0x20 + i, 2), EncodeFlat1(24 + i, 0x7d, 0, 10)});
    }
  };
  load.reference = [merge](const u32 *source, u32 *dest, bool active, u32) {
    const u32 byte = (source[0] >> (source[1] * 8u)) & 0xffu;
    const u32 extended = (byte & 0x80u) != 0 ? 0xff00u | byte : byte;
    for (u32 i = 0; active && i < 8; ++i) {
      dest[i] = merge(dest[i], (i & 2u) != 0 ? extended : byte, (i & 1u) != 0);
    }
  };
  load.finish = [](TestCase *test) {
    test->bda_mappings = {{GuestBase, 0}};
    test->compute_info.scratch_size_dwords = 2;
  };
  tests.push_back(MakeLaneTable(load));

  LaneTable store;
  store.name = "Rdna2FlatStoreD16Hi";
  store.opcodes = {O::FLAT_STORE_BYTE_D16_HI, O::FLAT_STORE_SHORT_D16_HI, O::FLAT_STORE_DWORD,
                   O::FLAT_LOAD_DWORD};
  store.sources = 3;
  for (const u32 word : {0x807f01ffu, 0x00fe8000u, 0xff345678u}) {
    for (u32 offset = 0; offset < 4; ++offset) {
      store.rows.push_back({word, offset, offset & 2u, 0xaaaa5555u, 0x12345678u});
    }
  }
  store.emit = [](std::vector<u32> *code) {
    AppendVMovU32(code, 12, 0);
    code->insert(code->end(), {EncodeFlat0(0x1c, 1, 0), EncodeFlat1(0, 0x7d, 20, 12)});
    code->insert(code->end(), {EncodeFlat0(0x1c, 1, 4), EncodeFlat1(0, 0x7d, 21, 12)});
    code->insert(code->end(), {EncodeFlat0(0x19, 1, 0), EncodeFlat1(0, 0x7d, 1, 2)});
    code->insert(code->end(), {EncodeFlat0(0x1b, 1, 4), EncodeFlat1(0, 0x7d, 1, 3)});
    code->insert(code->end(), {EncodeFlat0(0x0c, 1, 0), EncodeFlat1(20, 0x7d, 0, 12)});
    code->insert(code->end(), {EncodeFlat0(0x0c, 1, 4), EncodeFlat1(21, 0x7d, 0, 12)});
  };
  store.reference = [](const u32 *source, u32 *dest, bool active, u32) {
    if (active) {
      const u32 byte = source[1] * 8u, half = source[2] * 8u;
      dest[0] = (dest[0] & ~(0xffu << byte)) | (((source[0] >> 16u) & 0xffu) << byte);
      dest[1] = (dest[1] & ~(0xffffu << half)) | ((source[0] >> 16u) << half);
    }
  };
  store.finish = [](TestCase *test) { test->compute_info.scratch_size_dwords = 2; };
  tests.push_back(MakeLaneTable(store));
  return tests;
}

// LDS atomics: every lane owns eight bytes, the form without and the form with a returned value.
std::vector<TestCase> Rdna2DsCases() {
  using O = ShaderOpcode;
  std::vector<TestCase> tests;
  const auto as_float = [](u32 bits) { return std::bit_cast<float>(bits); };
  struct Atomic {
    const char *name;
    u32 opcode, return_opcode;
    O decoded, return_decoded;
    std::vector<std::vector<u32>> rows; // memory, data0, data1
    std::function<u32(u32 memory, u32 data0, u32 data1)> update;
  };
  // Pairs of finite values, infinities, both zeros and a quiet NaN.
  std::vector<std::vector<u32>> floats;
  constexpr u32 values[] = {0x00000000u, 0x80000000u, 0x3f800000u, 0xc0200000u, 0x7f7fffffu,
                            0x7f800000u, 0xff800000u, 0x7fc00000u};
  for (u32 a : values) {
    for (u32 b : values) {
      floats.push_back({a, b, 0x12345678u});
    }
  }
  auto sums = floats;
  std::erase_if(sums, [](const auto &row) { // The sign of the NaN of inf - inf is not specified.
    return (row[0] ^ row[1]) == 0x80000000u && (row[0] & 0x7fffffffu) == 0x7f800000u;
  });
  sums.push_back({0x00000001u, 0x00000001u, 0}); // Denormals are kept.
  sums.push_back({0x00800000u, 0x80000001u, 0});
  auto compares = floats;
  compares.push_back({0x00000001u, 0x00000001u, 5});
  compares.push_back({0x00000001u, 0x00000000u, 5});
  const auto minmax = [as_float](u32 a, u32 b, bool max) {
    if (std::isnan(as_float(a)) || std::isnan(as_float(b))) {
      return std::isnan(as_float(a)) ? b : a;
    }
    if (((a | b) & 0x7fffffffu) == 0) { // -0 is below +0.
      return max ? a & b : a | b;
    }
    return (max ? as_float(b) > as_float(a) : as_float(b) < as_float(a)) ? b : a;
  };
  const std::vector<std::vector<u32>> integers = {
      {5, 3, 7}, {3, 3, 7}, {0, 1, 0xffffffffu}, {0x80000000u, 0, 1}, {0xffffffffu, 0xffffffffu, 0},
      {0xf0f00ff0u, 0x00ff00ffu, 0x33000300u}, {0x12345678u, 0xffffffffu, 0x80000001u}};
  const std::vector<Atomic> atomics = {
      {"Rdna2DsRsub", 0x02, 0x22, O::DS_RSUB_U32, O::DS_RSUB_RTN_U32, integers,
       [](u32 memory, u32 data, u32) { return data - memory; }},
      {"Rdna2DsCmpst", 0x10, 0x30, O::DS_CMPST_B32, O::DS_CMPST_RTN_B32, integers,
       [](u32 memory, u32 compare, u32 data) { return memory == compare ? data : memory; }},
      {"Rdna2DsCmpstF32", 0x11, 0x31, O::DS_CMPST_F32, O::DS_CMPST_RTN_F32, compares,
       [as_float](u32 memory, u32 compare, u32 data) {
         return as_float(memory) == as_float(compare) ? data : memory;
       }},
      {"Rdna2DsAddF32", 0x15, 0x55, O::DS_ADD_F32, O::DS_ADD_RTN_F32, sums,
       [as_float](u32 memory, u32 data, u32) {
         return std::isnan(as_float(memory)) || std::isnan(as_float(data))
                    ? 0x7fc00000u
                    : std::bit_cast<u32>(as_float(memory) + as_float(data));
       }},
      {"Rdna2DsMinF32", 0x12, 0x32, O::DS_MIN_F32, O::DS_MIN_RTN_F32, floats,
       [minmax](u32 memory, u32 data, u32) { return minmax(memory, data, false); }},
      {"Rdna2DsMaxF32", 0x13, 0x33, O::DS_MAX_F32, O::DS_MAX_RTN_F32, floats,
       [minmax](u32 memory, u32 data, u32) { return minmax(memory, data, true); }},
      {"Rdna2DsMskor", 0x0c, 0x2c, O::DS_MSKOR_B32, O::DS_MSKOR_RTN_B32, integers,
       [](u32 memory, u32 mask, u32 data) { return (memory & ~mask) | data; }}};
  for (const auto &atomic : atomics) {
    LaneTable table;
    table.name = atomic.name;
    table.opcodes = {atomic.decoded, atomic.return_decoded, O::DS_WRITE_B32, O::DS_READ_B32};
    table.sources = 3;
    table.rows = atomic.rows;
    for (auto &row : table.rows) {
      row.insert(row.end(), {0xaaaa5555u, 0xaaaa5555u, 0xaaaa5555u});
    }
    table.emit = [atomic](std::vector<u32> *code) {
      code->push_back(EncodeVop2(0x1a, 10, InlineU32(3), 0)); // v10 = lane * 8
      for (u32 i = 0; i < 2; ++i) {
        code->insert(code->end(), {EncodeDs0(0x0d, i * 4), EncodeDs1(0, 1, 10)});
      }
      code->insert(code->end(), {EncodeDs0(atomic.opcode, 0), EncodeDs1Ex(0, 3, 2, 10)});
      code->insert(code->end(), {EncodeDs0(atomic.return_opcode, 4), EncodeDs1Ex(22, 3, 2, 10)});
      for (u32 i = 0; i < 2; ++i) {
        code->insert(code->end(), {EncodeDs0(0x36, i * 4), EncodeDs1(20 + i, 0, 10)});
      }
    };
    table.reference = [atomic](const u32 *source, u32 *dest, bool active, u32) {
      if (active) {
        dest[0] = dest[1] = atomic.update(source[0], source[1], source[2]);
        dest[2] = source[0];
      }
    };
    tests.push_back(MakeLaneTable(table));
  }

  // Two exchanges, their offsets in dwords and in blocks of 64 dwords.
  for (const bool wide : {false, true}) {
    LaneTable table;
    table.name = wide ? "Rdna2DsWrxchg2St64" : "Rdna2DsWrxchg2";
    table.opcodes = {wide ? O::DS_WRXCHG2ST64_RTN_B32 : O::DS_WRXCHG2_RTN_B32, O::DS_WRITE_B32,
                     O::DS_READ_B32};
    table.sources = 4;
    for (u32 i = 0; i < 60; ++i) {
      table.rows.push_back({0x1000u + i, 0x2000u + i, 0x3000u + i, 0x4000u + i, 1, 2, 3, 4});
    }
    const u32 second = wide ? 256 * 3 : 4 * 3;
    table.emit = [wide, second](std::vector<u32> *code) {
      code->push_back(EncodeVop2(0x1a, 10, InlineU32(wide ? 2 : 5), 0));
      code->insert(code->end(), {EncodeDs0(0x0d, 0), EncodeDs1(0, 1, 10)});
      code->insert(code->end(), {EncodeDs0(0x0d, second), EncodeDs1(0, 2, 10)});
      code->insert(code->end(), {EncodeDs0(wide ? 0x2f : 0x2e, 3u << 8u), EncodeDs1Ex(20, 4, 3, 10)});
      code->insert(code->end(), {EncodeDs0(0x36, 0), EncodeDs1(22, 0, 10)});
      code->insert(code->end(), {EncodeDs0(0x36, second), EncodeDs1(23, 0, 10)});
    };
    table.reference = [](const u32 *source, u32 *dest, bool active, u32) {
      if (active) {
        std::copy_n(source, 4, dest);
      }
    };
    tests.push_back(MakeLaneTable(table));
  }

  LaneTable bytes;
  bytes.name = "Rdna2DsReadByteD16";
  bytes.opcodes = {O::DS_READ_U8_D16, O::DS_READ_U8_D16_HI, O::DS_READ_I8_D16, O::DS_READ_I8_D16_HI,
                   O::DS_WRITE_B32};
  bytes.sources = 2;
  for (const u32 word : {0x807f01ffu, 0x00fe8000u, 0x12345678u}) {
    for (u32 offset = 0; offset < 4; ++offset) {
      bytes.rows.push_back({word, offset, 0xaaaa5555u, 0xaaaa5555u, 0x12345678u, 0x12345678u});
    }
  }
  bytes.emit = [](std::vector<u32> *code) {
    code->push_back(EncodeVop2(0x1a, 10, InlineU32(2), 0));
    code->insert(code->end(), {EncodeDs0(0x0d, 16), EncodeDs1(0, 1, 10)});
    code->push_back(EncodeVop2(0x25, 10, Vgpr(2), 10));
    for (u32 i = 0; i < 4; ++i) {
      code->insert(code->end(), {EncodeDs0(0xa2 + i, 16), EncodeDs1(20 + i, 0, 10)});
    }
  };
  bytes.reference = [](const u32 *source, u32 *dest, bool active, u32) {
    const u32 byte = (source[0] >> (source[1] * 8u)) & 0xffu;
    for (u32 i = 0; active && i < 4; ++i) {
      const u32 value = i >= 2 && (byte & 0x80u) != 0 ? 0xff00u | byte : byte;
      dest[i] = (i & 1u) != 0 ? (dest[i] & 0xffffu) | (value << 16u)
                              : (dest[i] & 0xffff0000u) | value;
    }
  };
  tests.push_back(MakeLaneTable(bytes));

  // Sixty lanes add one to the same dword.
  LaneTable shared;
  shared.name = "Rdna2DsAddF32Contention";
  shared.opcodes = {O::DS_ADD_F32, O::DS_WRITE_B32, O::DS_READ_B32, O::S_BARRIER};
  shared.sources = 2;
  shared.rows = {{0x3f800000u, 0x00000000u, 0xaaaa5555u}};
  shared.emit = [](std::vector<u32> *code) {
    AppendVMovU32(code, 10, 0);
    code->insert(code->end(), {EncodeDs0(0x0d, 0), EncodeDs1(0, 2, 10), EncodeSopp(0x0a, 0)});
    code->insert(code->end(), {EncodeDs0(0x15, 0), EncodeDs1(0, 1, 10), EncodeSopp(0x0a, 0)});
    code->insert(code->end(), {EncodeDs0(0x36, 0), EncodeDs1(20, 0, 10)});
  };
  shared.reference = [](const u32 *, u32 *dest, bool active, u32) {
    if (active) {
      dest[0] = std::bit_cast<u32>(static_cast<float>(std::popcount(LaneTable::Exec)));
    }
  };
  tests.push_back(MakeLaneTable(shared));
  return tests;
}

// One atomic operation: what it leaves in memory, given the memory and its operands in the order of
// the instruction. A buffer compare and swap takes the new value first, a DS one the value to compare.
struct AtomicForm {
  const char *name;
  const char *contention;
  bool lds;
  u32 opcode, return_opcode; // The buffer forms have one opcode: GLC returns the old value.
  ShaderOpcode decoded, return_decoded;
  u32 width; // In dwords.
  u32 operands;
  std::function<uint64_t(uint64_t memory, uint64_t data0, uint64_t data1)> update;
  std::vector<std::array<uint64_t, 3>> rows; // memory, data0, data1
  // The contention test: the shared cell, then the operands of the enabled lanes, by rank.
  uint64_t shared;
  std::function<std::array<uint64_t, 2>(uint64_t rank)> contend;
};

// The buffer cells follow every column of the table.
constexpr u32 AtomicCells = 64 * 64;

void AppendAtomic(std::vector<u32> *code, const AtomicForm &form, bool returns, u32 offset, u32 vdst) {
  const u32 data = LaneTable::FirstSource + form.width;
  if (form.lds) {
    code->insert(code->end(), {EncodeDs0(returns ? form.return_opcode : form.opcode, offset),
                               EncodeDs1Ex(vdst, data + form.width, data, 10)});
    return;
  }
  if (returns) { // The result replaces the first operand.
    for (u32 i = 0; i < form.width * form.operands; ++i) {
      code->push_back(EncodeVop1(0x01, vdst + i, Vgpr(data + i)));
    }
  }
  code->insert(code->end(), {EncodeMubuf0(form.opcode, offset, false, true, returns),
                             EncodeMubuf1(returns ? vdst : data, 12, 10)});
}

void AppendAtomicCell(std::vector<u32> *code, const AtomicForm &form, bool store, u32 offset, u32 reg) {
  if (form.lds) {
    const u32 opcode = store ? (form.width == 2 ? 0x4d : 0x0d) : (form.width == 2 ? 0x76 : 0x36);
    code->insert(code->end(), {EncodeDs0(opcode, offset), EncodeDs1(store ? 0 : reg, store ? reg : 0, 10)});
  } else {
    const u32 opcode = (store ? 0x1c : 0x0c) + form.width - 1;
    code->insert(code->end(), {EncodeMubuf0(opcode, offset), EncodeMubuf1(reg, 12, 10)});
  }
}

void AppendAtomicWords(std::vector<u32> *row, uint64_t value, u32 width) {
  row->push_back(static_cast<u32>(value));
  if (width == 2) {
    row->push_back(static_cast<u32>(value >> 32u));
  }
}

uint64_t AtomicWords(const u32 *words, u32 width, u32 stride = 1) {
  return words[0] | (width == 2 ? uint64_t{words[stride]} << 32u : 0u);
}

LaneTable AtomicTable(const AtomicForm &form) {
  using O = ShaderOpcode;
  const bool wide = form.width == 2;
  LaneTable table;
  table.opcodes = {form.decoded, form.return_decoded};
  if (form.lds) {
    table.opcodes.insert(table.opcodes.end(), {wide ? O::DS_READ_B64 : O::DS_READ_B32,
                                               wide ? O::DS_WRITE_B64 : O::DS_WRITE_B32});
  } else if (wide) {
    table.opcodes.insert(table.opcodes.end(), {O::BUFFER_LOAD_DWORDX2, O::BUFFER_STORE_DWORDX2});
  }
  table.sources = form.width * 3;
  return table;
}

// Every lane owns two cells: one for the form without a returned value, one for the other.
TestCase AtomicLanes(const AtomicForm &form) {
  auto table = AtomicTable(form);
  table.name = form.name;
  const u32 width = form.width, out = LaneTable::FirstDest;
  for (const auto &values : form.rows) {
    std::vector<u32> row;
    for (const auto value : values) {
      AppendAtomicWords(&row, value, width);
    }
    for (u32 i = 0; i < width * 4; ++i) {
      row.push_back(0xaaaa5555u + i);
    }
    table.rows.push_back(std::move(row));
  }
  table.emit = [=](std::vector<u32> *code) {
    AppendSetExec(code, ~uint64_t{0});
    AppendVMovLiteral(code, 10, form.lds ? 0 : AtomicCells * 4);
    code->push_back(EncodeVop2(0x1a, 11, InlineU32(4), 0));
    code->push_back(EncodeVop2(0x25, 10, Vgpr(11), 10)); // v10 = the cells + lane * 16
    AppendAtomicCell(code, form, true, 0, LaneTable::FirstSource);
    AppendAtomicCell(code, form, true, 8, LaneTable::FirstSource);
    AppendSetExec(code, LaneTable::Exec);
    // The exchange returns a value in both forms; the second one replaces it.
    AppendAtomic(code, form, false, 0, out + width * 2);
    AppendAtomic(code, form, true, 8, out + width * 2);
  };
  table.after = [=](std::vector<u32> *code) {
    AppendAtomicCell(code, form, false, 0, out);
    AppendAtomicCell(code, form, false, 8, out + width);
    if (!form.lds) {
      AppendVMovU32(code, 1, 0);
      AppendVMovU32(code, 2, 0);
      AppendAtomicCell(code, form, true, 0, 1);
      AppendAtomicCell(code, form, true, 8, 1);
    }
  };
  table.reference = [=](const u32 *source, u32 *dest, bool active, u32) {
    const auto memory = AtomicWords(source, width);
    const auto after = active ? form.update(memory, AtomicWords(source + width, width),
                                            AtomicWords(source + width * 2, width))
                              : memory;
    const auto set = [&](u32 slot, uint64_t value) {
      std::vector<u32> words;
      AppendAtomicWords(&words, value, width);
      std::ranges::copy(words, dest + slot * width);
    };
    set(0, after);
    set(1, after);
    if (active) {
      set(2, memory);
      if (!form.lds && form.operands == 2) {
        set(3, AtomicWords(source + width * 2, width));
      }
    }
  };
  if (!form.lds) {
    table.finish = [](TestCase *test) {
      Require(test->name, "table", test->initial.size() <= AtomicCells, "the cells overlap the table");
      test->initial.resize(AtomicCells + 64 * 4);
      test->expected.resize(test->initial.size());
    };
  }
  return MakeLaneTable(table);
}

// Sixty lanes update one cell. The returned values and the last one in memory are right when some
// order of the sixty operations, one after the other, gives them all.
TestCase AtomicContention(const AtomicForm &form) {
  auto table = AtomicTable(form);
  table.name = form.contention;
  const u32 width = form.width, out = LaneTable::FirstDest, sources = table.sources;
  constexpr u32 Unset = 0xaaaa5555u;
  for (u32 rank = 0; rank < 60; ++rank) {
    std::vector<u32> row;
    AppendAtomicWords(&row, form.shared, width);
    for (const auto value : form.contend(rank)) {
      AppendAtomicWords(&row, value, width);
    }
    row.insert(row.end(), width * 3, Unset); // The returned value and its copied operand, then the cell.
    table.rows.push_back(std::move(row));
  }
  table.emit = [=](std::vector<u32> *code) {
    AppendVMovLiteral(code, 10, form.lds ? 0 : AtomicCells * 4);
    if (form.lds) {
      AppendAtomicCell(code, form, true, 0, LaneTable::FirstSource);
      code->push_back(EncodeSopp(0x0a, 0));
    }
    AppendAtomic(code, form, true, 0, out);
    if (form.lds) {
      code->push_back(EncodeSopp(0x0a, 0));
      AppendAtomicCell(code, form, false, 0, out + width * 2);
    }
  };
  table.reference = [=](const u32 *source, u32 *dest, bool active, u32) {
    if (active && !form.lds && form.operands == 2) {
      std::copy_n(source + width * 2, width, dest + width);
    }
  };
  table.finish = [=](TestCase *test) {
    if (form.lds) {
      test->opcodes.push_back(ShaderOpcode::S_BARRIER);
    } else {
      for (auto *words : {&test->initial, &test->expected}) {
        words->resize(AtomicCells);
        AppendAtomicWords(words, form.shared, width);
      }
    }
    test->settle = [=, name = test->name, expected = test->expected](std::vector<u32> *words) {
      constexpr u32 lanes = LaneTable::Lanes;
      struct Operation {
        uint64_t data0, data1, returned;
      };
      std::vector<Operation> pending;
      const auto column = [&](u32 word, u32 lane) {
        return AtomicWords(words->data() + word * lanes + lane, width, lanes);
      };
      auto last = form.lds ? column(sources + width * 2, 0) : AtomicWords(words->data() + AtomicCells, width);
      for (u32 lane = 0; lane < lanes; ++lane) {
        if (((LaneTable::Exec >> lane) & 1u) != 0) {
          pending.push_back({column(width, lane), column(width * 2, lane), column(sources, lane)});
          Require(name, "cell", !form.lds || column(sources + width * 2, lane) == last,
                  "the lanes read different values");
        }
      }
      auto state = form.shared;
      while (!pending.empty()) {
        // An operation that changes nothing can always go first.
        auto next = std::ranges::find_if(pending, [&](const Operation &op) {
          return op.returned == state && form.update(state, op.data0, op.data1) == state;
        });
        if (next == pending.end()) {
          next = std::ranges::find(pending, state, &Operation::returned);
        }
        Require(name, "order", next != pending.end(),
                "no lane returned " + std::to_string(state) + ", " + std::to_string(pending.size()) +
                    " operations left");
        state = form.update(state, next->data0, next->data1);
        pending.erase(next);
      }
      Require(name, "order", state == last,
              "the cell holds " + std::to_string(last) + " instead of " + std::to_string(state));
      const auto settle = [&](size_t index) { (*words)[index] = expected[index]; };
      for (u32 lane = 0; lane < lanes; ++lane) {
        if (((LaneTable::Exec >> lane) & 1u) != 0) {
          for (u32 i = 0; i < width; ++i) {
            settle((sources + i) * lanes + lane);
            if (form.lds) {
              settle((sources + width * 2 + i) * lanes + lane);
            }
          }
        }
      }
      for (u32 i = 0; !form.lds && i < width; ++i) {
        settle(AtomicCells + i);
      }
    };
  };
  return MakeLaneTable(table);
}

// Every pair of 64-bit edges: carries between the halves, signs, halves that differ alone.
std::vector<std::array<uint64_t, 3>> AtomicPairs64() {
  constexpr uint64_t edges[] = {0ull,
                                1ull,
                                0xffffffffull,
                                0x100000000ull,
                                0x7fffffffffffffffull,
                                0x8000000000000000ull,
                                0x8000000080000000ull,
                                0xffffffffffffffffull,
                                0x123456789abcdef0ull,
                                0x12345678f0debc9aull};
  std::vector<std::array<uint64_t, 3>> rows;
  for (const auto a : edges) {
    for (const auto b : edges) {
      rows.push_back({a, b, 0x0f1e2d3c4b5a6978ull});
    }
  }
  return rows;
}

// Every pair against both operands of a compare and swap.
std::vector<std::array<uint64_t, 3>> AtomicCompares(std::vector<std::array<uint64_t, 3>> rows) {
  for (size_t i = 0, count = rows.size(); i < count; ++i) {
    rows.push_back({rows[i][0], rows[i][2], rows[i][1]});
  }
  return rows;
}

std::vector<TestCase> Rdna2AtomicCases() {
  using O = ShaderOpcode;
  std::vector<AtomicForm> forms;
  using Contend = std::array<uint64_t, 2>;
  const auto pairs = AtomicPairs64();
  // A different amount for every lane, whose sum crosses the halves.
  const auto amount = [](uint64_t rank) { return Contend{(rank + 1u) * 0x40000001ull, 0}; };
  const auto bit = [](uint64_t rank) { return Contend{1ull << rank, 0}; };
  // Values on both sides of zero, in no order; the low half runs against the high one.
  const auto spread = [](uint64_t rank) {
    const uint64_t value = rank * 37u % 60u;
    return Contend{((value - 30u) << 32u) | (100u - value), 0};
  };
  const auto smin = [](uint64_t a, uint64_t b, uint64_t) {
    return static_cast<int64_t>(b) < static_cast<int64_t>(a) ? b : a;
  };
  const auto smax = [](uint64_t a, uint64_t b, uint64_t) {
    return static_cast<int64_t>(b) > static_cast<int64_t>(a) ? b : a;
  };
  const auto umax = [](uint64_t a, uint64_t b, uint64_t) { return std::max(a, b); };
  const auto sub = [](uint64_t a, uint64_t b, uint64_t) { return a - b; };
  const auto bit_xor = [](uint64_t a, uint64_t b, uint64_t) { return a ^ b; };
  // Lane k replaces k by k + 1, in both halves.
  constexpr uint64_t Both = 0x100000001ull;

  const auto buffer64 = [&](const char *name, const char *contention, u32 opcode, O decoded, auto update,
                            uint64_t shared, std::function<Contend(uint64_t)> contend) {
    forms.push_back({name, contention, false, opcode, opcode, decoded, decoded, 2, 1, update, pairs,
                     shared, std::move(contend)});
  };
  buffer64("Rdna2BufferSubX2", "Rdna2BufferSubX2Contention", 0x53, O::BUFFER_ATOMIC_SUB_X2, sub,
           0x30000001dull, amount);
  buffer64("Rdna2BufferSMinX2", "Rdna2BufferSMinX2Contention", 0x55, O::BUFFER_ATOMIC_SMIN_X2, smin,
           0x1100000000ull, spread);
  buffer64("Rdna2BufferSMaxX2", "Rdna2BufferSMaxX2Contention", 0x57, O::BUFFER_ATOMIC_SMAX_X2, smax,
           0xfffffff000000000ull, spread);
  buffer64("Rdna2BufferUMaxX2", "Rdna2BufferUMaxX2Contention", 0x58, O::BUFFER_ATOMIC_UMAX_X2, umax, 5,
           spread);
  buffer64("Rdna2BufferXorX2", "Rdna2BufferXorX2Contention", 0x5b, O::BUFFER_ATOMIC_XOR_X2, bit_xor,
           0x5555555533333333ull, bit);
  forms.push_back({"Rdna2BufferCmpswapX2", "Rdna2BufferCmpswapX2Contention", false, 0x51, 0x51,
                   O::BUFFER_ATOMIC_CMPSWAP_X2, O::BUFFER_ATOMIC_CMPSWAP_X2, 2, 2,
                   [](uint64_t memory, uint64_t data, uint64_t compare) {
                     return memory == compare ? data : memory;
                   },
                   AtomicCompares(pairs), 0,
                   [](uint64_t rank) { return Contend{(rank + 1u) * Both, rank * Both}; }});

  std::vector<std::array<uint64_t, 3>> limits;
  for (const uint64_t a : {0ull, 1ull, 2ull, 0x7fffffffull, 0x80000000ull, 0xfffffffeull, 0xffffffffull}) {
    for (const uint64_t b : {0ull, 1ull, 2ull, 0x7fffffffull, 0x80000000ull, 0xfffffffeull, 0xffffffffull}) {
      limits.push_back({a, b, 0});
    }
  }
  const auto buffer32 = [&](const char *name, const char *contention, u32 opcode, O decoded, auto update) {
    forms.push_back({name, contention, false, opcode, opcode, decoded, decoded, 1, 1, update, limits, 3,
                     [](uint64_t) { return Contend{7, 0}; }}); // Sixty steps go round several times.
  };
  buffer32("Rdna2BufferInc", "Rdna2BufferIncContention", 0x3c, O::BUFFER_ATOMIC_INC,
           [](uint64_t memory, uint64_t limit, uint64_t) -> uint64_t {
             return memory >= limit ? 0u : memory + 1u;
           });
  buffer32("Rdna2BufferDec", "Rdna2BufferDecContention", 0x3d, O::BUFFER_ATOMIC_DEC,
           [](uint64_t memory, uint64_t limit, uint64_t) -> uint64_t {
             return memory == 0 || memory > limit ? limit : memory - 1u;
           });
  // Both zeros, a denormal, one, the largest value, infinities, quiet and signaling NaNs.
  std::vector<std::array<uint64_t, 3>> floats;
  constexpr u32 values[] = {0x00000000u, 0x80000000u, 0x00000001u, 0x3f800000u, 0x7f7fffffu,
                            0x7f800000u, 0xff800000u, 0x7fc00000u, 0x7f800001u};
  for (const u32 a : values) {
    for (const u32 b : values) {
      floats.push_back({a, 0x12345678u, b});
      floats.push_back({a, b, a});
    }
  }
  forms.push_back({"Rdna2BufferFcmpswap", "Rdna2BufferFcmpswapContention", false, 0x3e, 0x3e,
                   O::BUFFER_ATOMIC_FCMPSWAP, O::BUFFER_ATOMIC_FCMPSWAP, 1, 2,
                   [](uint64_t memory, uint64_t data, uint64_t compare) {
                     return std::bit_cast<float>(static_cast<u32>(memory)) ==
                                    std::bit_cast<float>(static_cast<u32>(compare))
                                ? data
                                : memory;
                   },
                   floats, 0, [](uint64_t rank) {
                     const auto bits = [](uint64_t value) {
                       return uint64_t{std::bit_cast<u32>(static_cast<float>(value))};
                     };
                     return Contend{bits(rank + 1u), bits(rank)};
                   }});

  const auto umin = [](uint64_t a, uint64_t b, uint64_t) { return std::min(a, b); };
  const auto add = [](uint64_t a, uint64_t b, uint64_t) { return a + b; };
  const auto bit_and = [](uint64_t a, uint64_t b, uint64_t) { return a & b; };
  const auto bit_or = [](uint64_t a, uint64_t b, uint64_t) { return a | b; };
  const auto shared64 = [&](const char *name, const char *contention, u32 opcode, O decoded, O returned,
                            auto update, uint64_t shared, std::function<Contend(uint64_t)> contend) {
    forms.push_back({name, contention, true, opcode, opcode + 0x20, decoded, returned, 2, 1, update, pairs,
                     shared, std::move(contend)});
  };
  shared64("Rdna2DsAddU64", "Rdna2DsAddU64Contention", 0x40, O::DS_ADD_U64, O::DS_ADD_RTN_U64, add,
           0xfffffffdull, amount);
  shared64("Rdna2DsSubU64", "Rdna2DsSubU64Contention", 0x41, O::DS_SUB_U64, O::DS_SUB_RTN_U64, sub,
           0x30000001dull, amount);
  shared64("Rdna2DsMinI64", "Rdna2DsMinI64Contention", 0x45, O::DS_MIN_I64, O::DS_MIN_RTN_I64, smin,
           0x1100000000ull, spread);
  shared64("Rdna2DsMaxI64", "Rdna2DsMaxI64Contention", 0x46, O::DS_MAX_I64, O::DS_MAX_RTN_I64, smax,
           0xfffffff000000000ull, spread);
  shared64("Rdna2DsMinU64", "Rdna2DsMinU64Contention", 0x47, O::DS_MIN_U64, O::DS_MIN_RTN_U64, umin,
           0xfffffffff0000000ull, spread);
  shared64("Rdna2DsMaxU64", "Rdna2DsMaxU64Contention", 0x48, O::DS_MAX_U64, O::DS_MAX_RTN_U64, umax, 5,
           spread);
  shared64("Rdna2DsAndB64", "Rdna2DsAndB64Contention", 0x49, O::DS_AND_B64, O::DS_AND_RTN_B64, bit_and,
           ~0ull, [](uint64_t rank) { return Contend{~(1ull << rank), 0}; });
  shared64("Rdna2DsOrB64", "Rdna2DsOrB64Contention", 0x4a, O::DS_OR_B64, O::DS_OR_RTN_B64, bit_or, 0, bit);
  shared64("Rdna2DsXorB64", "Rdna2DsXorB64Contention", 0x4b, O::DS_XOR_B64, O::DS_XOR_RTN_B64, bit_xor,
           0x5555555533333333ull, bit);
  // There is no exchange without a returned value: both forms are the same opcode.
  forms.push_back({"Rdna2DsWrxchgB64", "Rdna2DsWrxchgB64Contention", true, 0x6d, 0x6d,
                   O::DS_WRXCHG_RTN_B64, O::DS_WRXCHG_RTN_B64, 2, 1,
                   [](uint64_t, uint64_t data, uint64_t) { return data; }, pairs, 0,
                   [](uint64_t rank) { return Contend{(rank + 1u) * Both, 0}; }});
  forms.push_back({"Rdna2DsCmpstB64", "Rdna2DsCmpstB64Contention", true, 0x50, 0x70, O::DS_CMPST_B64,
                   O::DS_CMPST_RTN_B64, 2, 2,
                   [](uint64_t memory, uint64_t compare, uint64_t data) {
                     return memory == compare ? data : memory;
                   },
                   AtomicCompares(pairs), 0,
                   [](uint64_t rank) { return Contend{rank * Both, (rank + 1u) * Both}; }});

  std::vector<TestCase> tests;
  for (const auto &form : forms) {
    tests.push_back(AtomicLanes(form));
    tests.push_back(AtomicContention(form));
  }
  return tests;
}

// The exact sum of the products of the packed fields.
int64_t FieldDot(u32 a, u32 b, u32 bits, bool sign) {
  int64_t sum = 0;
  for (u32 shift = 0; shift < 32; shift += bits) {
    const auto field = [&](u32 word) {
      const int64_t value = (word >> shift) & ((1u << bits) - 1u);
      return sign && (value >> (bits - 1u)) != 0 ? value - (int64_t{1} << bits) : value;
    };
    sum += field(a) * field(b);
  }
  return sum;
}

std::vector<TestCase> Rdna2DotCases() {
  using O = ShaderOpcode;
  std::vector<TestCase> tests;
  const auto swap = [](u32 word) { return (word >> 16u) | (word << 16u); };
  struct Dot {
    const char *name;
    u32 opcode;
    O decoded;
    u32 bits;
    bool sign;
  };
  static constexpr Dot dots[] = {{"Rdna2Dot2I32I16", 0x14, O::V_DOT2_I32_I16, 16, true},
                                 {"Rdna2Dot2U32U16", 0x15, O::V_DOT2_U32_U16, 16, false},
                                 {"Rdna2Dot4I32I8", 0x16, O::V_DOT4_I32_I8, 8, true},
                                 {"Rdna2Dot4U32U8", 0x17, O::V_DOT4_U32_U8, 8, false},
                                 {"Rdna2Dot8I32I4", 0x18, O::V_DOT8_I32_I4, 4, true},
                                 {"Rdna2Dot8U32U4", 0x19, O::V_DOT8_U32_U4, 4, false}};
  std::vector<std::vector<u32>> rows;
  constexpr u32 fields[] = {0x00000000u, 0x00010001u, 0x80008000u, 0x7fff8000u,
                            0x7f80ff01u, 0x88888888u, 0xffffffffu, 0x12345678u};
  for (u32 a : fields) {
    for (u32 b : fields) {
      for (u32 c : {0u, 1u, 0x7fffffffu, 0x80000000u, 0xffffffffu}) {
        rows.push_back({a, b, c, 0xaaaa5555u, 0xaaaa5555u, 0xaaaa5555u, 0xaaaa5555u});
      }
    }
  }
  for (const auto &dot : dots) {
    LaneTable table;
    table.name = dot.name;
    table.opcodes = {dot.decoded};
    table.sources = 3;
    table.rows = rows;
    const u32 opcode = dot.opcode;
    const bool words = dot.bits == 16;
    table.emit = [=](std::vector<u32> *code) {
      AppendVop3p(code, opcode, 20, Vgpr(1), Vgpr(2), Vgpr(3), 7);
      code->push_back(EncodeVop3pWord0(opcode, 21, 7, 0, 0, true));
      code->push_back(EncodeVop3pWord1(Vgpr(1), Vgpr(2), Vgpr(3), 7));
      AppendVop3p(code, opcode, 22, Vgpr(1), Vgpr(2), InlineU32(5), 7);
      if (words) { // The halves of src0 trade places.
        AppendVop3p(code, opcode, 23, Vgpr(1), Vgpr(2), Vgpr(3), 6, 1);
      }
    };
    table.reference = [=](const u32 *source, u32 *dest, bool active, u32) {
      if (!active) {
        return;
      }
      const auto sum = FieldDot(source[0], source[1], dot.bits, dot.sign);
      const auto exact =
          sum + (dot.sign ? int64_t{static_cast<int32_t>(source[2])} : int64_t{source[2]});
      dest[0] = static_cast<u32>(exact);
      dest[1] = dot.sign ? static_cast<u32>(std::clamp<int64_t>(exact, INT32_MIN, INT32_MAX))
                         : static_cast<u32>(std::min<int64_t>(exact, UINT32_MAX));
      dest[2] = static_cast<u32>(sum + 5);
      if (words) {
        dest[3] = static_cast<u32>(FieldDot(swap(source[0]), source[1], 16, dot.sign)) + source[2];
      }
    };
    tests.push_back(MakeLaneTable(table));
  }

  // Sums that are exact in every order: the guide does not name the rounding steps.
  LaneTable half;
  half.name = "Rdna2Dot2F32F16";
  half.opcodes = {O::V_DOT2_F32_F16};
  half.sources = 3;
  const auto total = [](const u32 *source, u32 negate_low, u32 negate_high, bool swapped) {
    const u32 a = swapped ? (source[0] >> 16u) | (source[0] << 16u) : source[0];
    const double low = HalfValue((a & 0xffffu) ^ negate_low) * HalfValue(source[1] & 0xffffu);
    const double high = HalfValue(a >> 16u) * HalfValue((source[1] >> 16u) ^ negate_high);
    const double addend = std::bit_cast<float>(source[2]);
    for (const double part : {low, high, low + high, low + addend, high + addend, low + high + addend}) {
      if (!std::isnan(part) && double{static_cast<float>(part)} != part) {
        return std::pair{false, 0.0};
      }
    }
    // A NaN made from infinities has no specified sign.
    const double sum = low + high + addend;
    return std::pair{std::isnan(addend) || !std::isnan(sum), sum};
  };
  constexpr u32 halves[] = {0x0000, 0x8000, 0x3c00, 0xc200, 0x0001, 0x7bff, 0x7c00};
  for (u32 a : halves) {
    for (u32 b : halves) {
      for (u32 c : {0x00000000u, 0x80000000u, 0x42280000u, 0xff800000u, 0x7fc00000u}) {
        const std::vector<u32> row = {a | (b << 16u), 0x40003800u, c, 1, 2, 3, 4};
        const std::vector<u32> other = {b | 0x3c000000u, a | 0xb8000000u, c, 1, 2, 3, 4};
        for (const auto &candidate : {row, other}) {
          const auto plain = total(candidate.data(), 0, 0, false);
          // Neither does clamp name the sign of a zero.
          if (plain.first && !(plain.second == 0 && std::signbit(plain.second)) &&
              total(candidate.data(), 0x8000, 0x8000, false).first &&
              total(candidate.data(), 0, 0, true).first) {
            half.rows.push_back(candidate);
          }
        }
      }
    }
  }
  half.emit = [](std::vector<u32> *code) {
    AppendVop3p(code, 0x13, 20, Vgpr(1), Vgpr(2), Vgpr(3), 7);
    code->push_back(EncodeVop3pWord0(0x13, 21, 7, 0, 0, true));
    code->push_back(EncodeVop3pWord1(Vgpr(1), Vgpr(2), Vgpr(3), 7));
    AppendVop3p(code, 0x13, 22, Vgpr(1), Vgpr(2), Vgpr(3), 7, 0, 2, 1); // -src0.low, -src1.high
    AppendVop3p(code, 0x13, 23, Vgpr(1), Vgpr(2), Vgpr(3), 6, 1);
  };
  half.reference = [total](const u32 *source, u32 *dest, bool active, u32) {
    if (!active) {
      return;
    }
    const auto bits = [](double value) {
      return std::isnan(value) ? 0x7fc00000u : std::bit_cast<u32>(static_cast<float>(value));
    };
    const double plain = total(source, 0, 0, false).second;
    dest[0] = bits(plain);
    dest[1] = std::isnan(plain) ? 0u : bits(std::clamp(plain, 0.0, 1.0));
    dest[2] = bits(total(source, 0x8000, 0x8000, false).second);
    dest[3] = bits(total(source, 0, 0, true).second);
  };
  tests.push_back(MakeLaneTable(half));
  return tests;
}

std::vector<TestCase> Rdna2Vop2Cases() {
  using O = ShaderOpcode;
  std::vector<TestCase> tests;
  // The right shifts of a byte or word, written to every byte and word of the destination.
  constexpr const char *shift_names[2][3] = {
      {"Rdna2LshrrevSdwaPad", "Rdna2LshrrevSdwaSext", "Rdna2LshrrevSdwaPreserve"},
      {"Rdna2AshrrevSdwaPad", "Rdna2AshrrevSdwaSext", "Rdna2AshrrevSdwaPreserve"}};
  for (const u32 sign : {0u, 1u}) {
    for (const u32 unused : {0u, 1u, 2u}) {
      LaneTable shift;
      shift.name = shift_names[sign][unused];
      shift.opcodes = {sign != 0 ? O::V_ASHRREV_I32 : O::V_LSHRREV_B32};
      shift.sources = 2;
      for (const u32 value : {0x00000000u, 0x80000001u, 0x12345678u, 0xa1b2c3d4u, 0x7f80ff00u, 0xffffffffu}) {
        for (const u32 count : {0u, 1u, 7u, 8u, 15u, 16u, 31u, 32u, 39u, 255u}) {
          shift.rows.push_back({~count << 16u | count << 8u | 0x5au, value, 0xa1b2c3d4u, 0x5e6f7081u,
                                0xa1b2c3d4u, 0x5e6f7081u, 0xa1b2c3d4u, 0x5e6f7081u, 0x5e6f7081u});
        }
      }
      shift.emit = [=](std::vector<u32> *code) {
        const u32 opcode = sign != 0 ? 0x18 : 0x16;
        for (u32 selector = 0; selector < 6; ++selector) { // Count = byte 1, value = the full register.
          code->push_back(EncodeVop2(opcode, 20 + selector, 249, 2));
          code->push_back(EncodeVop2Sdwa(1, selector, unused, 1));
        }
        code->push_back(EncodeVop2(opcode, 26, 249, 2)); // The high word in and out.
        code->push_back(EncodeVop2Sdwa(1, 5, unused, 1, 5, 0, sign));
      };
      shift.reference = [=](const u32 *source, u32 *dest, bool active, u32) {
        const u32 count = (source[0] >> 8u) & 31u;
        const auto shifted = [&](u32 value) {
          return sign != 0 ? static_cast<u32>(static_cast<int32_t>(value) >> count) : value >> count;
        };
        const u32 high = sign != 0 ? static_cast<u32>(static_cast<int32_t>(source[1]) >> 16) : source[1] >> 16u;
        for (u32 i = 0; active && i < 7; ++i) {
          const u32 selector = std::min(i, 5u), result = shifted(i == 6 ? high : source[1]);
          const u32 offset = selector < 4 ? selector * 8u : (selector - 4u) * 16u;
          const u32 field = selector < 4 ? 0xffu : 0xffffu;
          u32 filled = result & field;
          if (unused == 1 && (filled & (field ^ (field >> 1u))) != 0) {
            filled |= ~field;
          }
          dest[i] = (filled << offset) | (unused == 2 ? dest[i] & ~(field << offset) : 0u);
        }
      };
      tests.push_back(MakeLaneTable(shift));
    }
  }
  LaneTable ldexp;
  ldexp.name = "Rdna2LdexpF16";
  ldexp.opcodes = {O::V_LDEXP_F16};
  ldexp.sources = 2;
  for (const u32 value : HalfEdges) {
    for (const int exponent : {0, 1, -1, 5, -10, -11, 24, 25, -24, -25, -26, 40, 41, 127, -127, 0x7fff,
                               -0x7fff, -0x8000}) {
      const u32 low = static_cast<u32>(exponent) & 0xffffu;
      ldexp.rows.push_back({value | (~value << 16u), low | (~low << 16u), 0xaaaa5555u, 0xaaaa5555u,
                            0xaaaa5555u, 0xaaaa5555u, 0xaaaa5555u, 0xaaaa5555u});
      ldexp.rows.push_back({(value << 16u) | 0x3c00u, (low << 16u) | 0x0001u, 0x12345678u, 0x12345678u,
                            0x12345678u, 0x12345678u, 0x12345678u, 0x12345678u});
    }
  }
  ldexp.emit = [](std::vector<u32> *code) {
    code->push_back(EncodeVop2(0x3b, 20, Vgpr(1), 2));
    AppendVop3(code, 0x13b, 21, Vgpr(1), Vgpr(2), 0, 0, 0, true);          // clamp
    AppendVop3(code, 0x13b, 22, Vgpr(1), Vgpr(2), 0, 1, 0, false, 0, 1);   // -|src0|
    AppendVop3(code, 0x13b, 23, Vgpr(1), 193);                             // An inline -1.
    code->push_back(EncodeVop2(0x3b, 24, 249, 2)); // High words in, high word out.
    code->push_back(EncodeVop2Sdwa(1, 5, 2, 5, 5));
    code->push_back(EncodeVop2(0x3b, 25, 250, 2)); // Every lane reads itself, negated.
    code->push_back(EncodeVop2Dpp(1, 0xe4, 0xf, 0xf, 1));
  };
  ldexp.reference = [](const u32 *source, u32 *dest, bool active, u32) {
    if (!active) {
      return;
    }
    const auto scale = [](u32 half, u32 exponent) {
      half &= 0xffffu;
      if (std::isnan(HalfValue(half))) {
        return half | 0x200u;
      }
      return HalfBits(std::ldexp(HalfValue(half), static_cast<int16_t>(exponent)));
    };
    const auto low = [&](u32 slot, u32 half) { dest[slot] = (dest[slot] & 0xffff0000u) | half; };
    const u32 plain = scale(source[0], source[1]);
    low(0, plain);
    const double value = HalfValue(plain);
    low(1, std::isnan(value) || value <= 0 ? 0u : HalfBits(std::min(value, 1.0)));
    low(2, scale(source[0] | 0x8000u, source[1]));
    low(3, scale(source[0], 0xffffu));
    dest[4] = (dest[4] & 0xffffu) | (scale(source[0] >> 16u, source[1] >> 16u) << 16u);
    low(5, scale(source[0] ^ 0x8000u, source[1]));
  };
  tests.push_back(MakeLaneTable(ldexp));

  LaneTable dot;
  dot.name = "Rdna2Dot4cI32I8";
  dot.opcodes = {O::V_DOT4C_I32_I8};
  dot.sources = 2;
  constexpr u32 fields[] = {0x00000000u, 0x01010101u, 0x80808080u, 0x7f7f7f7fu,
                            0x7f80ff01u, 0xffffffffu, 0x12345678u};
  for (u32 a : fields) {
    for (u32 b : fields) {
      for (u32 c : {0u, 0x7fffffffu, 0x80000000u, 0xffffffffu}) {
        dot.rows.push_back({a, b, c, c});
      }
    }
  }
  dot.emit = [](std::vector<u32> *code) {
    code->push_back(EncodeVop2(0x0d, 20, Vgpr(1), 2));
    code->push_back(EncodeVop2(0x0d, 21, 250, 2));
    code->push_back(EncodeVop2Dpp(1, 0xe4));
  };
  dot.reference = [](const u32 *source, u32 *dest, bool active, u32) {
    for (u32 i = 0; active && i < 2; ++i) {
      dest[i] += static_cast<u32>(FieldDot(source[0], source[1], 8, true));
    }
  };
  tests.push_back(MakeLaneTable(dot));
  return tests;
}

// D = EXEC = the new mask, SCC = it is not zero; the next vector write sees it. The B32 forms leave
// EXEC_HI and the SGPR after D alone.
TestCase WriteExecForms(bool b64) {
  using O = ShaderOpcode;
  struct Input {
    uint64_t exec, source;
  };
  constexpr Input inputs[] = {{0xff00ff00f0f0f0f0ull, 0x0ff00ff0ccccccccull},
                              {0xffffffffffffffffull, 0xffffffffffffffffull},
                              {0x00000000ffffffffull, 0ull},
                              {0x0123456789abcdefull, 0x0123456789abcdefull}};
  constexpr u32 sentinel = 0x13579bdfu;
  const u32 threads = b64 ? 64 : 32;
  TestCase test;
  test.name = b64 ? "Rdna2WriteExecB64" : "Rdna2WriteExecB32";
  auto &code = test.code;
  // The operands come from the buffer: words 0-15 are the masks.
  for (const auto &in : inputs) {
    for (const uint64_t value : {in.exec, in.source}) {
      test.initial.insert(test.initial.end(),
                          {static_cast<u32>(value), static_cast<u32>(value >> 32u)});
    }
  }
  test.expected = test.initial;
  for (u32 i = 0; i < test.initial.size(); ++i) {
    AppendVMovU32(&code, 3, i * 4);
    AppendBufferLoadDword(&code, 4, 3);
    code.push_back(EncodeVop1(0x02, 60 + i, Vgpr(4))); // v_readfirstlane_b32
  }
  for (const bool second : {false, true}) {
    const u32 opcode = (b64 ? 0x39u : 0x46u) + (second ? 1u : 0u);
    for (u32 row = 0; row < std::size(inputs); ++row) {
      const auto &in = inputs[row];
      const uint64_t full = second ? in.source & ~in.exec : ~in.source & in.exec;
      const uint64_t result = b64 ? full : (full & 0xffffffffull) | (in.exec & ~0xffffffffull);
      const u32 scc = (b64 ? full : full & 0xffffffffull) != 0 ? 1u : 0u;
      AppendVMovU32(&code, 2, 0);
      AppendSMovLiteral(&code, 3, sentinel);
      code.push_back(EncodeSopc(0x06, InlineU32(0), InlineU32(scc))); // The opposite SCC.
      code.push_back(EncodeSMovB32(126, 60 + row * 4));
      code.push_back(EncodeSMovB32(127, 61 + row * 4));
      code.push_back(EncodeSop1(opcode, 2, 62 + row * 4));
      const u32 snapshots[] = {2, 3, 126, 127, 253};
      for (u32 i = 0; i < std::size(snapshots); ++i) {
        code.push_back(EncodeSMovB32(20 + i, snapshots[i]));
      }
      AppendVMovU32(&code, 2, 1);
      code.push_back(EncodeSop1(0x04, 126, 193u));
      const u32 expected[] = {static_cast<u32>(result),
                              b64 ? static_cast<u32>(result >> 32u) : sentinel,
                              static_cast<u32>(result), static_cast<u32>(result >> 32u), scc};
      for (u32 i = 0; i < std::size(expected); ++i) {
        AppendStoreSgprAtLaneDwordOffset(&code, 20 + i, 0, static_cast<u32>(test.expected.size()));
        test.expected.insert(test.expected.end(), threads, expected[i]);
      }
      AppendStoreVgprAtLaneDwordOffset(&code, 2, 0, static_cast<u32>(test.expected.size()));
      for (u32 lane = 0; lane < threads; ++lane) {
        test.expected.push_back(static_cast<u32>((result >> lane) & 1u));
      }
    }
  }
  AppendEnd(&code);
  test.initial.resize(test.expected.size());
  test.opcodes = {b64 ? O::S_ANDN1_WREXEC_B64 : O::S_ANDN1_WREXEC_B32,
                  b64 ? O::S_ANDN2_WREXEC_B64 : O::S_ANDN2_WREXEC_B32,
                  O::S_MOV_B32, O::S_MOV_B64, O::S_CMP_EQ_U32, O::V_READFIRSTLANE_B32, O::V_MOV_B32,
                  O::V_LSHLREV_B32, O::V_ADD_NC_U32, O::BUFFER_LOAD_DWORD, O::BUFFER_STORE_DWORD,
                  O::S_ENDPGM};
  test.compute_info.threads_num[0] = threads;
  test.compute_info.threads_num[1] = test.compute_info.threads_num[2] = 1;
  test.compute_info.thread_ids_num = 1;
  test.compute_info.wave_size = b64 ? 64 : 32;
  test.has_compute_info = true;
  return test;
}

std::vector<TestCase> Rdna2ScalarCases() {
  using O = ShaderOpcode;
  std::vector<TestCase> tests;
  tests.push_back(WriteExecForms(true));
  tests.push_back(WriteExecForms(false));

  // One row at a time: three source words, then the result and SCC.
  TestCase bfe;
  bfe.name = "Rdna2SBfeI64";
  const auto extract = [](uint64_t value, u32 field) {
    const u32 offset = field & 0x3fu, width = (field >> 16u) & 0x7fu;
    const auto shifted = static_cast<int64_t>(value) >> offset;
    if (width == 0) {
      return uint64_t{0};
    }
    if (width >= 64) {
      return static_cast<uint64_t>(shifted);
    }
    const uint64_t bits = static_cast<uint64_t>(shifted) & ((uint64_t{1} << width) - 1u);
    return ((bits >> (width - 1u)) & 1u) != 0 ? bits | (~uint64_t{0} << width) : bits;
  };
  auto &code = bfe.code;
  const auto store = [&](uint64_t result) { // s[10:11], SCC
    code.push_back(EncodeSMovB32(12, 253));
    for (u32 i = 0; i < 3; ++i) {
      code.push_back(EncodeVop1(0x01, 5, 10 + i));
      AppendStoreVgpr(&code, 5, static_cast<u32>(bfe.expected.size()));
      bfe.expected.push_back(i == 0   ? static_cast<u32>(result)
                             : i == 1 ? static_cast<u32>(result >> 32u)
                                      : u32{result != 0});
    }
  };
  for (const uint64_t value : {0x0123456789abcdefull, 0xfedcba9876543210ull, 0x8000000000000000ull,
                               0x00000000ffffffffull}) {
    for (const u32 offset : {0u, 1u, 31u, 32u, 63u}) {
      for (const u32 width : {0u, 1u, 31u, 32u, 33u, 63u, 64u, 127u}) {
        // The bits outside the two fields are ignored.
        const u32 field = 0xff80ffc0u | offset | (width << 16u);
        for (const u32 word : {static_cast<u32>(value), static_cast<u32>(value >> 32u), field}) {
          const auto index = static_cast<u32>(bfe.expected.size());
          AppendVMovU32(&code, 3, index * 4);
          AppendBufferLoadDword(&code, 4, 3);
          code.push_back(EncodeVop1(0x02, 6 + index % 6, Vgpr(4)));
          bfe.expected.push_back(word);
        }
        const auto result = extract(value, field);
        code.push_back(EncodeSopc(0x06, InlineU32(0), InlineU32(result != 0)));
        code.push_back(EncodeSop2(0x2a, 10, 6, 8));
        bfe.initial.insert(bfe.initial.end(), bfe.expected.end() - 3, bfe.expected.end());
        store(result);
        bfe.initial.resize(bfe.expected.size());
      }
    }
  }
  // A literal source is sign extended. s8 still selects every bit from bit 63 up.
  code.push_back(EncodeSop2(0x2a, 10, 255, 8));
  code.push_back(0x80000001u);
  store(extract(0xffffffff80000001ull, 0xffffffffu));
  AppendEnd(&code);
  bfe.initial.resize(bfe.expected.size());
  bfe.opcodes = {O::S_BFE_I64, O::S_MOV_B32, O::S_CMP_EQ_U32, O::V_READFIRSTLANE_B32, O::V_MOV_B32,
                 O::BUFFER_LOAD_DWORD, O::BUFFER_STORE_DWORD, O::S_ENDPGM};
  tests.push_back(std::move(bfe));
  return tests;
}

// Every exponent and both signs, with mantissas around the rounding ties.
std::vector<u32> HalfSamples() {
  std::vector<u32> values(std::begin(HalfEdges), std::end(HalfEdges));
  for (u32 exponent = 0; exponent < 32; ++exponent) {
    for (const u32 mantissa : {0x000u, 0x001u, 0x003u, 0x155u, 0x200u, 0x2abu, 0x3feu, 0x3ffu}) {
      values.push_back((exponent << 10u) | mantissa);
      values.push_back(0x8000u | (exponent << 10u) | mantissa);
    }
  }
  return values;
}

// 0.5 ULP: the nearest integer, ties to even. NaN gives 0, as the f32 forms do.
u32 NormalizedHalf(u32 half, bool sign) {
  const double value = HalfValue(half & 0xffffu);
  if (std::isnan(value)) {
    return 0;
  }
  const double scaled = std::clamp(value, sign ? -1.0 : 0.0, 1.0) * (sign ? 32767.0 : 65535.0);
  return static_cast<u32>(static_cast<int32_t>(std::nearbyint(scaled))) & 0xffffu;
}

std::vector<TestCase> Rdna2Vop1Cases() {
  using O = ShaderOpcode;
  struct Form {
    const char *name;
    u32 opcode;
    O decoded;
    u32 (*result)(u32 half);
  };
  static constexpr Form forms[] = {
      {"Rdna2FrexpMantF16", 0x59, O::V_FREXP_MANT_F16,
       [](u32 half) {
         const double value = HalfValue(half);
         int exponent = 0;
         return std::isfinite(value) ? HalfBits(std::frexp(value, &exponent)) : half;
       }},
      {"Rdna2FrexpExpI16F16", 0x5a, O::V_FREXP_EXP_I16_F16,
       [](u32 half) {
         const double value = HalfValue(half);
         int exponent = 0;
         if (std::isfinite(value)) {
           std::frexp(value, &exponent);
         }
         return static_cast<u32>(exponent) & 0xffffu;
       }},
      {"Rdna2CvtNormI16F16", 0x63, O::V_CVT_NORM_I16_F16,
       [](u32 half) { return NormalizedHalf(half, true); }},
      {"Rdna2CvtNormU16F16", 0x64, O::V_CVT_NORM_U16_F16,
       [](u32 half) { return NormalizedHalf(half, false); }}};
  std::vector<TestCase> tests;
  for (const auto &form : forms) {
    LaneTable table;
    table.name = form.name;
    table.opcodes = {form.decoded};
    table.sources = 1;
    const auto samples = HalfSamples();
    for (size_t i = 0; i < samples.size(); ++i) {
      table.rows.push_back({samples[i] | (samples[(i * 7 + 3) % samples.size()] << 16u), 0xaaaa5555u,
                            0x5555aaaau, 0xaaaa5555u, 0x5555aaaau});
    }
    const u32 opcode = form.opcode;
    table.emit = [=](std::vector<u32> *code) {
      code->push_back(EncodeVop1(opcode, 20, Vgpr(1)));
      AppendVop3(code, 0x180 + opcode, 21, Vgpr(1), 0, 0, 1, 0, false, 0, 1); // -|src0|
      code->push_back(EncodeVop1(opcode, 22, 249)); // The high word in and out.
      code->push_back(EncodeVop1Sdwa(1, 5, 2, 5));
      code->push_back(EncodeVop1(opcode, 23, 250)); // Every lane reads itself.
      code->push_back(EncodeVop1Dpp(1, 0xe4));
    };
    table.reference = [result = form.result](const u32 *source, u32 *dest, bool active, u32) {
      if (!active) {
        return;
      }
      const u32 low = source[0] & 0xffffu;
      dest[0] = (dest[0] & 0xffff0000u) | result(low);
      dest[1] = (dest[1] & 0xffff0000u) | result(low | 0x8000u);
      dest[2] = (dest[2] & 0xffffu) | (result(source[0] >> 16u) << 16u);
      dest[3] = (dest[3] & 0xffff0000u) | result(low);
    };
    tests.push_back(MakeLaneTable(table));
  }
  // F64: the integer limits, ties, the values floor(x + 0.5) gets wrong, 2^52 and beyond, denormals.
  std::vector<uint64_t> doubles(std::begin(DoubleEdges), std::end(DoubleEdges));
  for (const double value : {0.5, 1.5, 2.5, 0.49999999999999994, 0.75, 1.0, 2.0, 4.0, 1e-300, 1e300, 3.999999999,
                             2147483647.0, 2147483647.5, 2147483648.0, 2147483648.5, 2147483649.0,
                             4294967295.0, 4294967295.5, 4294967296.0, 1e10, 4503599627370495.5,
                             4503599627370497.0, 9007199254740993.0, 0x1p-1022, 0x1p-1023, 0x1p-1042,
                             0x1p-1043, 0x1p-1074, 0x1.8p-1050, 0x1.fffffffffffffp-1}) {
    doubles.push_back(std::bit_cast<uint64_t>(value));
  }
  struct WideForm {
    const char *name;
    u32 opcode;
    O decoded;
    bool wide;
    bool signaling; // The result for a signaling NaN does not depend on the IEEE mode.
    uint64_t (*result)(double value, uint64_t bits);
  };
  static constexpr WideForm wide_forms[] = {
      {"Rdna2CvtI32F64", 0x03, O::V_CVT_I32_F64, false, true,
       [](double value, uint64_t) -> uint64_t {
         return std::isnan(value) ? 0u
                                  : static_cast<u32>(static_cast<int32_t>(
                                        std::clamp(std::trunc(value), -2147483648.0, 2147483647.0)));
       }},
      {"Rdna2CvtU32F64", 0x15, O::V_CVT_U32_F64, false, true,
       [](double value, uint64_t) -> uint64_t {
         return std::isnan(value) ? 0u : static_cast<u32>(std::clamp(std::trunc(value), 0.0, 4294967295.0));
       }},
      {"Rdna2RndneF64", 0x19, O::V_RNDNE_F64, true, false,
       [](double value, uint64_t bits) {
         return std::isnan(value) ? bits : std::bit_cast<uint64_t>(std::nearbyint(value));
       }},
      {"Rdna2SqrtF64", 0x34, O::V_SQRT_F64, true, false,
       [](double value, uint64_t) { return std::bit_cast<uint64_t>(std::sqrt(value)); }},
      {"Rdna2FrexpExpI32F64", 0x3c, O::V_FREXP_EXP_I32_F64, false, true,
       [](double value, uint64_t) -> uint64_t {
         int exponent = 0;
         if (std::isfinite(value)) {
           std::frexp(value, &exponent);
         }
         return static_cast<u32>(exponent);
       }},
      {"Rdna2FrexpMantF64", 0x3d, O::V_FREXP_MANT_F64, true, false,
       [](double value, uint64_t bits) {
         int exponent = 0;
         return std::isfinite(value) ? std::bit_cast<uint64_t>(std::frexp(value, &exponent)) : bits;
       }}};
  for (const auto &form : wide_forms) {
    LaneTable table;
    table.name = form.name;
    table.opcodes = {form.decoded};
    table.sources = 2;
    table.float_mode = 0xc0;
    const u32 width = form.wide ? 2 : 1, opcode = form.opcode;
    const bool conversion = opcode == 0x03 || opcode == 0x15;
    for (const uint64_t bits : doubles) {
      const bool signaling = std::isnan(std::bit_cast<double>(bits)) && ((bits >> 51u) & 1u) == 0u;
      if (signaling && !form.signaling) {
        continue;
      }
      std::vector<u32> row = {static_cast<u32>(bits), static_cast<u32>(bits >> 32u)};
      for (u32 i = 0; i < width * 3; ++i) {
        row.push_back(0xaaaa5555u + i);
      }
      table.rows.push_back(std::move(row));
    }
    table.emit = [=](std::vector<u32> *code) {
      code->push_back(EncodeVop1(opcode, 20, Vgpr(1)));
      AppendVop3(code, 0x180 + opcode, 20 + width, Vgpr(1), 0, 0, 1, 0, false, 0, 1); // -|src0|
      // Clamp only controls the inexact exception of a conversion.
      AppendVop3(code, 0x180 + opcode, 20 + width * 2, Vgpr(1), 0, 0, 0, 0, conversion, 0, 1);
    };
    table.reference = [=, result = form.result](const u32 *source, u32 *dest, bool active, u32) {
      const uint64_t bits = source[0] | (uint64_t{source[1]} << 32u);
      constexpr uint64_t sign = 1ull << 63u;
      const uint64_t values[] = {bits, bits | sign, bits ^ sign};
      for (u32 i = 0; active && i < 3; ++i) {
        const auto value = result(std::bit_cast<double>(values[i]), values[i]);
        for (u32 word = 0; word < width; ++word) {
          dest[i * width + word] = static_cast<u32>(value >> (word * 32u));
        }
      }
    };
    if (opcode == 0x34) {
      table.finish = [](TestCase *test) {
        // The guide allows 2^29 ULP, and names neither the sign nor the payload of the NaNs.
        test->settle = [expected = test->expected](std::vector<u32> *words) {
          constexpr u32 lanes = LaneTable::Lanes, columns = 8;
          for (size_t index = 0; index < words->size(); ++index) {
            const auto column = index / lanes % columns;
            if (column < 2 || column % 2 != 0) {
              continue;
            }
            const auto read = [&](const std::vector<u32> &from) {
              return std::bit_cast<double>(from[index] | (uint64_t{from[index + lanes]} << 32u));
            };
            const double want = read(expected), got = read(*words);
            if ((std::isnan(want) && std::isnan(got)) ||
                (std::isfinite(want) && want != 0 && std::abs(got - want) <= std::ldexp(want, 29 - 53))) {
              (*words)[index] = expected[index];
              (*words)[index + lanes] = expected[index + lanes];
            }
          }
        };
      };
    }
    tests.push_back(MakeLaneTable(table));
  }
  return tests;
}

std::vector<TestCase> Rdna2Vop3Cases() {
  using O = ShaderOpcode;
  std::vector<TestCase> tests;
  constexpr u32 integers[] = {0u, 1u, 0xffffffffu, 0x7fffffffu, 0x80000000u, 0x80000001u, 0x40000000u};

  LaneTable sum;
  sum.name = "Rdna2AddSubNcI32";
  sum.opcodes = {O::V_ADD_NC_I32, O::V_SUB_NC_I32};
  sum.sources = 2;
  for (u32 a : integers) {
    for (u32 b : integers) {
      sum.rows.push_back({a, b, 1, 2, 3, 4});
    }
  }
  sum.emit = [](std::vector<u32> *code) {
    AppendVop3(code, 0x37f, 20, Vgpr(1), Vgpr(2));
    AppendVop3(code, 0x37f, 21, Vgpr(1), Vgpr(2), 0, 0, 0, true);
    AppendVop3(code, 0x376, 22, Vgpr(1), Vgpr(2));
    AppendVop3(code, 0x376, 23, Vgpr(1), Vgpr(2), 0, 0, 0, true);
  };
  sum.reference = [](const u32 *source, u32 *dest, bool active, u32) {
    const int64_t a = static_cast<int32_t>(source[0]), b = static_cast<int32_t>(source[1]);
    for (u32 i = 0; active && i < 2; ++i) {
      const int64_t exact = i == 0 ? a + b : a - b;
      dest[i * 2] = static_cast<u32>(exact);
      dest[i * 2 + 1] = static_cast<u32>(std::clamp<int64_t>(exact, INT32_MIN, INT32_MAX));
    }
  };
  tests.push_back(MakeLaneTable(sum));

  LaneTable saturated;
  saturated.name = "Rdna2AddSubNcU32Clamp";
  saturated.opcodes = {O::V_ADD_NC_U32, O::V_SUB_NC_U32, O::V_SUBREV_NC_U32};
  saturated.sources = 2;
  for (u32 a : integers) {
    for (u32 b : integers) {
      saturated.rows.push_back({a, b, 1, 2, 3, 4, 5, 6});
    }
  }
  saturated.emit = [](std::vector<u32> *code) {
    for (u32 i = 0; i < 3; ++i) {
      AppendVop3(code, 0x125 + i, 20 + i * 2, Vgpr(1), Vgpr(2));
      AppendVop3(code, 0x125 + i, 21 + i * 2, Vgpr(1), Vgpr(2), 0, 0, 0, true);
    }
  };
  saturated.reference = [](const u32 *source, u32 *dest, bool active, u32) {
    const int64_t a = source[0], b = source[1];
    const int64_t exact[] = {a + b, a - b, b - a};
    for (u32 i = 0; active && i < 3; ++i) {
      dest[i * 2] = static_cast<u32>(exact[i]);
      dest[i * 2 + 1] = static_cast<u32>(std::clamp<int64_t>(exact[i], 0, UINT32_MAX));
    }
  };
  tests.push_back(MakeLaneTable(saturated));

  // The long form of the f16 VOP2 operations, with the sign modifiers and clamp.
  for (const bool clamp : {false, true}) {
    LaneTable half;
    half.name = clamp ? "Rdna2BinaryF16Clamp" : "Rdna2BinaryF16SourceModifiers";
    half.opcodes = {O::V_ADD_F16, O::V_SUB_F16, O::V_SUBREV_F16, O::V_MUL_F16,
                    O::V_FMAC_F16, O::V_MAX_F16, O::V_MIN_F16};
    half.sources = 2;
    constexpr u32 values[] = {0x3c00, 0x4000, 0xb800, 0x4200, 0xc100, 0x3555, 0x3bff, 0x0201, 0x8301, 0x7bff};
    for (const u32 a : values) {
      for (const u32 b : values) {
        half.rows.push_back({0x12340000u | a, 0xabcd0000u | b, 0xaaaa5555u, 0xaaaa5555u, 0xaaaa5555u,
                             0xaaaa5555u, 0xaaaa3800u, 0xaaaa5555u, 0xaaaa5555u});
      }
    }
    constexpr std::array<u32, 7> opcodes = {0x132, 0x133, 0x134, 0x135, 0x136, 0x139, 0x13a};
    half.emit = [=](std::vector<u32> *code) {
      for (u32 i = 0; i < opcodes.size(); ++i) { // -src0, |src1|
        AppendVop3(code, opcodes[i], 20 + i, Vgpr(1), Vgpr(2), 0, 2, 0, clamp, 0, 1);
      }
    };
    half.reference = [=](const u32 *source, u32 *dest, bool active, u32) {
      const double a = -HalfValue(source[0] & 0xffffu), b = std::fabs(HalfValue(source[1] & 0xffffu));
      const double exact[] = {a + b, a - b, b - a, a * b, a * b + 0.5, std::max(a, b), std::min(a, b)};
      for (u32 i = 0; active && i < std::size(exact); ++i) {
        dest[i] = (dest[i] & 0xffff0000u) | HalfBits(clamp ? std::clamp(exact[i], 0.0, 1.0) : exact[i]);
      }
    };
    tests.push_back(MakeLaneTable(half));
  }

  // Mode 0xf0 also keeps the f32 denormals; the f64 results are those of mode 0xc0.
  LaneTable wide;
  wide.name = "Rdna2F64KeepingF32Denormals";
  wide.opcodes = {O::V_ADD_F64, O::V_MUL_F64, O::V_ADD_F32};
  wide.sources = 5;
  for (const uint64_t a : DoubleEdges) {
    for (const uint64_t b : DoubleEdges) {
      const double x = std::bit_cast<double>(a), y = std::bit_cast<double>(b);
      if (std::isfinite(x) && std::isfinite(y)) {
        wide.rows.push_back({static_cast<u32>(a), static_cast<u32>(a >> 32u), static_cast<u32>(b),
                             static_cast<u32>(b >> 32u), 0x00400001u, 1, 2, 3, 4, 5});
      }
    }
  }
  wide.emit = [](std::vector<u32> *code) {
    AppendVop3(code, 0x164, 20, Vgpr(1), Vgpr(3));
    AppendVop3(code, 0x165, 22, Vgpr(1), Vgpr(3));
    code->push_back(EncodeVop2(0x03, 24, InlineU32(0), 5));
  };
  wide.reference = [](const u32 *source, u32 *dest, bool active, u32) {
    const auto read = [&](u32 word) {
      return std::bit_cast<double>(source[word] | (uint64_t{source[word + 1]} << 32u));
    };
    const double results[] = {read(0) + read(2), read(0) * read(2)};
    for (u32 i = 0; active && i < 2; ++i) {
      const auto bits = std::bit_cast<uint64_t>(results[i]);
      dest[i * 2] = static_cast<u32>(bits);
      dest[i * 2 + 1] = static_cast<u32>(bits >> 32u);
    }
    dest[4] = active ? source[4] : dest[4];
  };
  wide.finish = [](TestCase *test) {
    test->requires_f32_denorm_preserve = true;
    test->required_spirv = {"DenormPreserve 32"};
  };
  tests.push_back(MakeLaneTable(wide));

  // The 65-bit signed sum: 64 bits in the VGPR pair, the sign bit in the SGPR pair.
  LaneTable mad;
  mad.name = "Rdna2MadI64I32";
  mad.opcodes = {O::V_MAD_I64_I32, O::V_CNDMASK_B32};
  mad.sources = 4;
  for (u32 a : integers) {
    for (u32 b : integers) {
      for (const uint64_t c : {0ull, 1ull, ~0ull, 0x7fffffffffffffffull, 0x8000000000000000ull,
                               0xc000000000000000ull, 0x00000000ffffffffull}) {
        mad.rows.push_back({a, b, static_cast<u32>(c), static_cast<u32>(c >> 32u), 1, 2, 3, 4, 5, 6});
      }
    }
  }
  mad.emit = [](std::vector<u32> *code) {
    AppendVop3B(code, 0x177, 20, 20, Vgpr(1), Vgpr(2), Vgpr(3));
    AppendVop3B(code, 0x177, 23, 22, Vgpr(1), Vgpr(2), 255);
    code->push_back(0x80000001u); // Sign extended.
  };
  mad.after = [](std::vector<u32> *code) {
    AppendVop3(code, 0x101, 22, InlineU32(0), InlineU32(1), 20);
    AppendVop3(code, 0x101, 25, InlineU32(0), InlineU32(1), 22);
  };
  mad.reference = [](const u32 *source, u32 *dest, bool active, u32) {
    const int64_t product = int64_t{static_cast<int32_t>(source[0])} * static_cast<int32_t>(source[1]);
    const uint64_t addends[] = {source[2] | (uint64_t{source[3]} << 32u), 0xffffffff80000001ull};
    for (u32 i = 0; i < 2; ++i) {
      const uint64_t result = static_cast<uint64_t>(product) + addends[i];
      // Bit 64 = the two sign extensions plus the carry out of bit 63.
      const u32 carry = result < addends[i] ? 1u : 0u;
      const u32 bit64 = (static_cast<u32>(product < 0) + static_cast<u32>(addends[i] >> 63u) + carry) & 1u;
      if (active) {
        dest[i * 3] = static_cast<u32>(result);
        dest[i * 3 + 1] = static_cast<u32>(result >> 32u);
      }
      dest[i * 3 + 2] = active ? bit64 : 0u;
    }
  };
  tests.push_back(MakeLaneTable(mad));

  for (const bool sign : {true, false}) {
    LaneTable pack;
    pack.name = sign ? "Rdna2CvtPknormI16F16" : "Rdna2CvtPknormU16F16";
    pack.opcodes = {sign ? O::V_CVT_PKNORM_I16_F16 : O::V_CVT_PKNORM_U16_F16};
    pack.sources = 2;
    const auto samples = HalfSamples();
    const auto at = [&](size_t index) { return samples[index % samples.size()]; };
    for (size_t i = 0; i < samples.size(); ++i) {
      pack.rows.push_back({at(i) | (at(i * 7 + 3) << 16u), at(i * 5 + 1) | (at(i * 11 + 2) << 16u), 1, 2});
    }
    const u32 opcode = sign ? 0x312 : 0x313;
    pack.emit = [opcode](std::vector<u32> *code) {
      AppendVop3(code, opcode, 20, Vgpr(1), Vgpr(2));
      AppendVop3(code, opcode, 21, Vgpr(1), Vgpr(2), 0, 2, 3, false, 0, 1); // -src0.high, |src1.high|
    };
    pack.reference = [sign](const u32 *source, u32 *dest, bool active, u32) {
      if (active) {
        dest[0] = NormalizedHalf(source[0], sign) | (NormalizedHalf(source[1], sign) << 16u);
        dest[1] = NormalizedHalf((source[0] >> 16u) ^ 0x8000u, sign) |
                  (NormalizedHalf((source[1] >> 16u) & 0x7fffu, sign) << 16u);
      }
    };
    tests.push_back(MakeLaneTable(pack));
  }

  LaneTable ldexp;
  ldexp.name = "Rdna2LdexpF64";
  ldexp.opcodes = {O::V_LDEXP_F64};
  ldexp.sources = 3;
  ldexp.float_mode = 0xc0;
  std::vector<uint64_t> values(std::begin(DoubleEdges), std::end(DoubleEdges));
  values.insert(values.end(), {0x3ff8000000000001ull, 0x4007ffffffffffffull, 0x0008000000000003ull});
  for (const uint64_t value : values) {
    // Only the IEEE mode decides whether a signaling NaN becomes quiet.
    if (std::isnan(std::bit_cast<double>(value)) && ((value >> 51u) & 1u) == 0u) {
      continue;
    }
    for (const int exponent : {0, 1, -1, 52, -52, 1023, 1024, 2046, 2047, 2097, 2098, -1021, -1022, -1023,
                               -1074, -1075, -1076, -1991, -2098, -2099, 5000, -5000, INT32_MAX, INT32_MIN}) {
      ldexp.rows.push_back({static_cast<u32>(value), static_cast<u32>(value >> 32u),
                            static_cast<u32>(exponent), 1, 2, 3, 4});
    }
  }
  ldexp.emit = [](std::vector<u32> *code) {
    AppendVop3(code, 0x168, 20, Vgpr(1), Vgpr(3));
    AppendVop3(code, 0x168, 22, Vgpr(1), Vgpr(3), 0, 1, 0, false, 0, 1); // -|src0|
  };
  ldexp.reference = [](const u32 *source, u32 *dest, bool active, u32) {
    for (u32 i = 0; active && i < 2; ++i) {
      uint64_t bits = source[0] | (uint64_t{source[1]} << 32u);
      bits |= i == 0 ? 0 : uint64_t{1} << 63u;
      const double value = std::bit_cast<double>(bits);
      const int exponent = static_cast<int32_t>(source[2]);
      if (!std::isnan(value)) {
        bits = std::bit_cast<uint64_t>(std::ldexp(value, exponent));
      }
      dest[i * 2] = static_cast<u32>(bits);
      dest[i * 2 + 1] = static_cast<u32>(bits >> 32u);
    }
  };
  tests.push_back(MakeLaneTable(ldexp));
  LaneTable fixup;
  fixup.name = "Rdna2DivFixupF16";
  fixup.opcodes = {O::V_DIV_FIXUP_F16};
  fixup.sources = 3;
  constexpr auto edges = std::size(HalfEdges);
  for (size_t i = 0; i < edges; ++i) {
    for (size_t j = 0; j < edges; ++j) {
      const auto pair = [](u32 low, u32 high) { return low | (high << 16u); };
      fixup.rows.push_back({pair(HalfEdges[(i * 5 + j) % edges], HalfEdges[(i + j * 7) % edges]),
                            pair(HalfEdges[i], HalfEdges[(j * 3 + 1) % edges]),
                            pair(HalfEdges[j], HalfEdges[(i * 3 + 2) % edges]), 0xaaaa5555u, 0xaaaa5555u,
                            0xaaaa5555u, 0xaaaa5555u});
    }
  }
  fixup.emit = [](std::vector<u32> *code) {
    AppendVop3(code, 0x35f, 20, Vgpr(1), Vgpr(2), Vgpr(3));
    AppendVop3(code, 0x35f, 21, Vgpr(1), Vgpr(2), Vgpr(3), 0, 0xf);             // High words.
    AppendVop3(code, 0x35f, 22, Vgpr(1), Vgpr(2), Vgpr(3), 2, 0, false, 0, 6);  // -|src1|, -src2
    AppendVop3(code, 0x35f, 23, Vgpr(1), 242, Vgpr(3), 0, 0x8);                 // src1 = 1.0
  };
  fixup.reference = [](const u32 *source, u32 *dest, bool active, u32) {
    if (!active) {
      return;
    }
    const auto touch_up = [](u32 q, u32 d, u32 n) -> u32 {
      q &= 0xffffu, d &= 0xffffu, n &= 0xffffu;
      const double denominator = HalfValue(d), numerator = HalfValue(n);
      const u32 sign = (d ^ n) & 0x8000u;
      if (std::isnan(numerator)) {
        return n | 0x200u;
      }
      if (std::isnan(denominator)) {
        return d | 0x200u;
      }
      if ((denominator == 0 && numerator == 0) || (std::isinf(denominator) && std::isinf(numerator))) {
        return 0xfe00u;
      }
      if (denominator == 0 || std::isinf(numerator)) {
        return sign | 0x7c00u;
      }
      if (std::isinf(denominator) || numerator == 0) {
        return sign;
      }
      return sign | (q & 0x7fffu);
    };
    dest[0] = (dest[0] & 0xffff0000u) | touch_up(source[0], source[1], source[2]);
    dest[1] = (dest[1] & 0xffffu) |
              (touch_up(source[0] >> 16u, source[1] >> 16u, source[2] >> 16u) << 16u);
    dest[2] = (dest[2] & 0xffff0000u) | touch_up(source[0], source[1] | 0x8000u, source[2] ^ 0x8000u);
    dest[3] = (dest[3] & 0xffffu) | (touch_up(source[0], 0x3c00u, source[2]) << 16u);
  };
  tests.push_back(MakeLaneTable(fixup));
  return tests;
}

// Encodings that must keep stopping with a message.
void CheckRdna2Unsupported(const char *name, const std::vector<u32> &words) {
  namespace D = ShaderRecompiler::Decoder;
  D::Instruction decoded;
  auto code = words;
  code.resize(4);
  D::DecodeInstruction(code, 0, decoded);
  Require(name, "decode", decoded.opcode == ShaderOpcode::UNSUPPORTED,
          "the encoding should be refused");
}

using Rdna2Family = std::pair<const char *, std::vector<TestCase> (*)()>;
constexpr Rdna2Family Rdna2Families[] = {
    {"compare", Rdna2CompareCases},
    {"typed-d16", Rdna2TypedD16Cases},
    {"flat-d16", Rdna2FlatD16Cases},
    {"ds", Rdna2DsCases},
    {"atomic", Rdna2AtomicCases},
    {"dot", Rdna2DotCases},
    {"vop2", Rdna2Vop2Cases},
    {"scalar", Rdna2ScalarCases},
    {"vop1", Rdna2Vop1Cases},
    {"vop3", Rdna2Vop3Cases},
};

void CheckRdna2Limits() {
  // RDNA2 has no SDWA or DPP form of the f64 class compare.
  CheckRdna2Unsupported("V_CMP_CLASS_F64 SDWA", {EncodeVopc(0xa8, 249, 3), EncodeVopcSdwa(1)});
  CheckRdna2Unsupported("V_CMP_CLASS_F64 DPP", {EncodeVopc(0xa8, 250, 3), EncodeVop1Dpp(1, 0xe4)});
  for (const u32 opcode : {0x02, 0x10, 0x11, 0x15, 0x22, 0x2c, 0x2e, 0x2f, 0x31, 0x32, 0x33, 0x55, 0x41,
                           0x45, 0x46, 0x47, 0x48, 0x49, 0x4b, 0x50, 0x60, 0x61, 0x65, 0x66, 0x67, 0x69,
                           0x6a, 0x6b, 0x6d}) {
    CheckRdna2Unsupported("DS atomic GDS", {EncodeDs0(opcode, 0, true), EncodeDs1Ex(3, 2, 1, 0)});
  }
  // AMD's documents disagree on the high half of V_SAT_PK_U8_I16.
  CheckRdna2Unsupported("V_SAT_PK_U8_I16", {EncodeVop1(0x62, 3, Vgpr(0))});
  CheckRdna2Unsupported("V_SAT_PK_U8_I16 VOP3", {EncodeVop3Word0(0x1e2, 3), EncodeVop3Word1(Vgpr(0), 0)});
  for (const u32 opcode : {0x59u, 0x5au, 0x63u, 0x64u}) { // No clamp on these results.
    CheckRdna2Unsupported("F16 conversion clamp",
                          {EncodeVop3Word0(0x180 + opcode, 3, 0, 0, true), EncodeVop3Word1(Vgpr(0), 0)});
  }
  // RDNA2 has no SDWA or DPP form of the f64 instructions; the f64 results have no clamp here.
  for (const u32 opcode : {0x03u, 0x15u, 0x19u, 0x34u, 0x3cu, 0x3du}) {
    CheckRdna2Unsupported("F64 SDWA", {EncodeVop1(opcode, 4, 249), EncodeVop1Sdwa(0, 6, 0, 6)});
    CheckRdna2Unsupported("F64 DPP", {EncodeVop1(opcode, 4, 250), EncodeVop1Dpp(0, 0xe4)});
    if (opcode != 0x03u && opcode != 0x15u) {
      CheckRdna2Unsupported("F64 clamp",
                            {EncodeVop3Word0(0x180 + opcode, 4, 0, 0, true), EncodeVop3Word1(Vgpr(0), 0)});
    }
  }
  CheckRdna2Unsupported("V_DIV_FIXUP_F16 clamp", {EncodeVop3Word0(0x35f, 3, 0, 0, true),
                                                  EncodeVop3Word1(Vgpr(0), Vgpr(1), Vgpr(2))});
  // The effect of omod on a half depends on the denormal mode.
  CheckRdna2Unsupported("V_ADD_F16 omod",
                        {EncodeVop3Word0(0x132, 3), EncodeVop3Word1(Vgpr(0), Vgpr(1), 0, 1)});
  // V_MULLIT_F32 and the f64 division helpers: the guide does not define their results.
  for (const u32 opcode : {0x150u, 0x160u, 0x16eu, 0x170u}) {
    CheckRdna2Unsupported("undefined VOP3",
                          {EncodeVop3Word0(opcode, 4), EncodeVop3Word1(Vgpr(0), Vgpr(0), Vgpr(0))});
  }
  // Opcodes AMD's documents describe in two ways.
  for (const u32 opcode : {0x06u, 0x07u}) {
    CheckRdna2Unsupported("ambiguous VOP2", {EncodeVop2(opcode, 3, Vgpr(0), 1)});
  }
  CheckRdna2Unsupported("ambiguous VOP3", {EncodeVop3Word0(0x140, 3), EncodeVop3Word1(Vgpr(0), Vgpr(1), Vgpr(2))});
  CheckRdna2Unsupported("V_LDEXP_F64 clamp",
                        {EncodeVop3Word0(0x168, 3, 0, 0, true), EncodeVop3Word1(Vgpr(0), Vgpr(2))});
  CheckRdna2Unsupported("V_LDEXP_F64 exponent sign",
                        {EncodeVop3Word0(0x168, 3), EncodeVop3Word1(Vgpr(0), Vgpr(2), 0, 0, 2)});
  CheckRdna2Unsupported("V_MAD_I64_I32 clamp",
                        {EncodeVop3BWord0(0x177, 3, 20) | (1u << 15u), EncodeVop3Word1(Vgpr(0), Vgpr(1), Vgpr(2))});
  const auto dot = [](u32 opcode, u32 op_sel_hi, u32 op_sel, u32 neg_hi, u32 neg, u32 src1) {
    CheckRdna2Unsupported("dot modifiers",
                          {EncodeVop3pWord0(opcode, 3, op_sel_hi, op_sel, neg_hi),
                           EncodeVop3pWord1(Vgpr(0), src1, Vgpr(2), op_sel_hi, neg)});
  };
  dot(0x13, 7, 4, 0, 0, Vgpr(1)); // The addend has no half,
  dot(0x13, 3, 0, 0, 0, Vgpr(1));
  dot(0x13, 7, 0, 0, 4, Vgpr(1)); // and no sign.
  dot(0x14, 7, 0, 0, 1, Vgpr(1)); // Integers have no sign modifier.
  dot(0x16, 7, 1, 0, 0, Vgpr(1)); // Bytes and nibbles have no selector.
  dot(0x18, 6, 0, 0, 0, Vgpr(1));
  dot(0x14, 7, 0, 0, 0, 242); // An inline 1.0 as integer fields.
  // V_DOT4C_I32_I8 has no VOP3 form. The exponent of V_LDEXP_F16 has no float modifier.
  CheckRdna2Unsupported("V_DOT4C_I32_I8 VOP3",
                        {EncodeVop3Word0(0x10d, 3), EncodeVop3Word1(Vgpr(0), Vgpr(1))});
  CheckRdna2Unsupported("V_LDEXP_F16 VOP3 exponent sign",
                        {EncodeVop3Word0(0x13b, 3), EncodeVop3Word1(Vgpr(0), Vgpr(1), 0, 0, 2)});
  CheckRdna2Unsupported("V_LDEXP_F16 SDWA exponent sign",
                        {EncodeVop2(0x3b, 3, 249, 1), EncodeVop2Sdwa(0, 6, 0, 6, 6, 0, 0, 0, 0, 1)});
  CheckRdna2Unsupported("V_LDEXP_F16 DPP exponent sign",
                        {EncodeVop2(0x3b, 3, 250, 1), EncodeVop2Dpp(0, 0xe4, 0xf, 0xf, 0, 0, 1)});
}
