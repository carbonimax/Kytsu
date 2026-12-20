#include "common/abi.h"
#include "loader/symbolDatabase.h"

#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>

namespace Libs {
void InitTextToSpeech2_1(Loader::SymbolDatabase* symbols);
namespace LibJson2 {
void InitNet_1_Json2(Loader::SymbolDatabase* symbols);
} // namespace LibJson2
} // namespace Libs

namespace {

// sce::Json::Value storage (32 bytes, type at 28).
struct alignas(8) Value {
	uint8_t bytes[32];
};

template <typename F>
F Find(const Loader::SymbolDatabase& symbols, const char* nid) {
	const auto* record = symbols.FindByNid(nid, Loader::SymbolType::Func);
	EXPECT_NE(record, nullptr) << nid;
	return record != nullptr ? reinterpret_cast<F>(record->vaddr) : nullptr;
}

TEST(Json2, UnsignedValueArrayAndStringCompare) {
	Loader::SymbolDatabase symbols;
	Libs::LibJson2::InitNet_1_Json2(&symbols);

	const auto uint_ctor = Find<Value*(KYTY_SYSV_ABI*)(Value*, uint64_t)>(symbols, "x4AUdbhpRB0");
	const auto get_uint  = Find<const uint64_t*(KYTY_SYSV_ABI*)(const Value*)>(symbols, "sn4HNCtNRzY");
	const auto set_array = Find<void(KYTY_SYSV_ABI*)(Value*, const void*)>(symbols, "195ad-jAsTU");
	const auto equals    = Find<bool(KYTY_SYSV_ABI*)(const void*, const char*)>(symbols, "VbFjEs--uiA");
	const auto get_type  = Find<uint32_t(KYTY_SYSV_ABI*)(const Value*)>(symbols, "SHtAad20YYM");
	const auto dtor      = Find<void(KYTY_SYSV_ABI*)(Value*)>(symbols, "WTtYf+cNnXI");
	const auto array_ctor = Find<void*(KYTY_SYSV_ABI*)(void*)>(symbols, "JP-PtKMiI1E");
	const auto push_back  = Find<void(KYTY_SYSV_ABI*)(void*, const Value*)>(symbols, "zQtLRTqceMY");
	const auto array_size = Find<size_t(KYTY_SYSV_ABI*)(const void*)>(symbols, "rQGJeNjOuUk");
	const auto array_dtor = Find<void(KYTY_SYSV_ABI*)(void*)>(symbols, "HJ8GpRT1aiw");
	const auto get_array  = Find<const void*(KYTY_SYSV_ABI*)(const Value*)>(symbols, "ONT8As5R1ug");
	const auto str_ctor   = Find<void*(KYTY_SYSV_ABI*)(void*, const char*)>(symbols, "9KUZFjI1IxA");
	const auto str_dtor   = Find<void(KYTY_SYSV_ABI*)(void*)>(symbols, "cG1VE2HMl6c");
	ASSERT_FALSE(::testing::Test::HasFailure());

	Value number {};
	uint_ctor(&number, 0xfedcba9876543210ull);
	EXPECT_EQ(get_type(&number), 3u); // unsigned integer
	EXPECT_EQ(*get_uint(&number), 0xfedcba9876543210ull);

	void* array[1] {};
	array_ctor(array);
	push_back(array, &number);
	push_back(array, &number);

	Value holder {};
	uint_ctor(&holder, 1);
	set_array(&holder, array);
	EXPECT_EQ(get_type(&holder), 6u); // array
	EXPECT_EQ(array_size(get_array(&holder)), 2u);
	EXPECT_EQ(*get_uint(&holder), 0u) << "not a number: the shared zero";
	// The value owns a copy: the source array can go first.
	array_dtor(array);
	EXPECT_EQ(array_size(get_array(&holder)), 2u);

	void* str[1] {};
	str_ctor(str, "abc");
	EXPECT_TRUE(equals(str, "abc"));
	EXPECT_FALSE(equals(str, "abd"));
	EXPECT_FALSE(equals(str, nullptr));
	str_dtor(str);

	dtor(&holder);
	dtor(&number);
}

TEST(TextToSpeech2, SpeakCloseAndTerminateAreRegistered) {
	Loader::SymbolDatabase symbols;
	Libs::InitTextToSpeech2_1(&symbols);

	for (const char* nid: {"8ntsRd07EQA", "t4e879M-cSw", "SoWHuVW0gpU"}) {
		const auto func = Find<int(KYTY_SYSV_ABI*)()>(symbols, nid);
		ASSERT_NE(func, nullptr);
		EXPECT_EQ(func(), 0) << nid;
	}
}

} // namespace

int main(int argc, char** argv) {
	testing::InitGoogleTest(&argc, argv);
	return RUN_ALL_TESTS();
}
