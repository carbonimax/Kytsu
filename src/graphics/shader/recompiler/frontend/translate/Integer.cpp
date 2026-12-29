#include "graphics/shader/recompiler/frontend/translate/Translator.h"

#include <array>

namespace Libs::Graphics::ShaderRecompiler::Frontend {

void Translator::Integer16Shift(const Decoder::Instruction& inst, IR::ValueOpcode opcode,
                                bool arithmetic) {
	const auto value  = ReadU16AsU32(inst.src1, arithmetic);
	const auto count  = ir.BitwiseAnd(ReadU16AsU32(inst.src0, false), IR::U32(IR::Value(15u)));
	const auto result = IR::U32(ir.Emit(opcode, {value, count}));
	Write16Bits(DestinationOperand(inst), result);
}

void Translator::Integer16Binary(const Decoder::Instruction& inst, IR::ValueOpcode opcode,
                                 bool sign) {
	const auto lhs    = ReadU16AsU32(inst.src0, sign);
	const auto rhs    = ReadU16AsU32(inst.src1, sign);
	const auto result = IR::U32(ir.Emit(opcode, {lhs, rhs}));
	Write16Bits(DestinationOperand(inst), result);
}

void Translator::Integer16Mad(const Decoder::Instruction& inst, bool sign) {
	const auto lhs    = ReadU16AsU32(inst.src0, sign);
	const auto rhs    = ReadU16AsU32(inst.src1, sign);
	auto       result = ir.IAdd(ir.IMul(lhs, rhs), ReadU16AsU32(inst.src2, sign));
	if (inst.dst.clamp) {
		result = Saturate16(result, sign);
	}
	Write16Bits(DestinationOperand(inst), result);
}

void Translator::Integer16Mad32(const Decoder::Instruction& inst, bool sign) {
	const auto lhs            = ReadU16AsU32(inst.src0, sign);
	const auto rhs            = ReadU16AsU32(inst.src1, sign);
	auto       addend_operand = inst.src2;
	addend_operand.op_sel     = false;
	auto addend               = ReadU32(addend_operand);
	if (inst.src2.op_sel) {
		// The high half is zero-extended for both signednesses (measured on RDNA2 by rps5e).
		addend = ir.ShiftRightLogical(addend, IR::U32(IR::Value(16u)));
	}
	const auto product = ir.IMul(lhs, rhs);
	auto       result  = ir.IAdd(product, addend);
	if (inst.dst.clamp) {
		if (sign) {
			// Overflow: the sum's sign differs from both operands' (the product cannot overflow).
			const auto overflow = ir.ShiftRightLogical(
			    ir.BitwiseAnd(ir.BitwiseXor(product, result), ir.BitwiseXor(addend, result)),
			    IR::U32(IR::Value(31u)));
			const auto saturated =
			    ir.BitwiseXor(ir.ShiftRightArithmetic(product, IR::U32(IR::Value(31u))),
			                  IR::U32(IR::Value(0x7fffffffu)));
			result = ir.Select(ir.INotEqual(overflow, IR::U32(IR::Value(0u))), saturated, result);
		} else {
			result = ir.Select(ir.ULessThan(result, product), IR::U32(IR::Value(0xffffffffu)),
			                   result);
		}
	}
	if (inst.dst.op_sel) {
		// The low 16 bits move to the high half; the low half is cleared.
		result = ir.ShiftLeftLogical(result, IR::U32(IR::Value(16u)));
	}
	auto destination   = DestinationOperand(inst);
	destination.op_sel = false;
	destination.clamp  = false;
	WriteOperand(destination, result);
}

void Translator::Integer16Ternary(const Decoder::Instruction& inst, IR::ValueOpcode opcode,
                                  bool sign) {
	const auto result = IR::U32(ir.Emit(
	    opcode, {ReadU16AsU32(inst.src0, sign), ReadU16AsU32(inst.src1, sign),
	             ReadU16AsU32(inst.src2, sign)}));
	Write16Bits(DestinationOperand(inst), result);
}

void Translator::PackedInteger16Shift(const Decoder::Instruction& inst, IR::ValueOpcode opcode,
                                      bool arithmetic) {
	const auto translate_lane = [&](bool high) {
		const auto count =
		    ir.BitwiseAnd(ReadU16LaneAsU32(inst.src0, high, false), IR::U32(IR::Value(15u)));
		const auto value = ReadU16LaneAsU32(inst.src1, high, arithmetic);
		return IR::U32(ir.Emit(opcode, {value, count}));
	};
	WriteOperand(DestinationOperand(inst),
	             PackU16Lanes(translate_lane(false), translate_lane(true)));
}

void Translator::PackedInteger16Binary(const Decoder::Instruction& inst, IR::ValueOpcode opcode,
                                       bool sign) {
	const auto translate_lane = [&](bool high) {
		const auto lhs = ReadU16LaneAsU32(inst.src0, high, sign);
		const auto rhs = ReadU16LaneAsU32(inst.src1, high, sign);
		return IR::U32(ir.Emit(opcode, {lhs, rhs}));
	};
	WriteOperand(DestinationOperand(inst),
	             PackU16Lanes(translate_lane(false), translate_lane(true)));
}

void Translator::PackedInteger16Mad(const Decoder::Instruction& inst, bool sign) {
	const auto translate_lane = [&](bool high) {
		const auto lhs = ReadU16LaneAsU32(inst.src0, high, false);
		const auto rhs = ReadU16LaneAsU32(inst.src1, high, false);
		return ir.IAdd(ir.IMul(lhs, rhs), ReadU16LaneAsU32(inst.src2, high, sign));
	};
	WriteOperand(DestinationOperand(inst),
	             PackU16Lanes(translate_lane(false), translate_lane(true)));
}

IR::U1 Translator::U64MaskBinary(const Decoder::Instruction& inst, IR::ValueOpcode opcode,
                                 bool negate_rhs, bool negate_result) {
	const auto lhs = ReadMask(inst.src0);
	auto       rhs = ReadMask(inst.src1);
	if (negate_rhs) {
		rhs = ir.LogicalNot(rhs);
	}
	auto result = IR::U1(ir.Emit(opcode, {lhs, rhs}));
	return negate_result ? ir.LogicalNot(result) : result;
}

void Translator::S_U64_MASK(const Decoder::Instruction& inst, IR::ValueOpcode logical_opcode,
                            IR::ValueOpcode bit_opcode, bool negate_rhs, bool negate_result,
                            bool unary) {
	const auto invocation_result =
	    unary ? ir.LogicalNot(ReadMask(inst.src0))
	          : U64MaskBinary(inst, logical_opcode, negate_rhs, negate_result);
	const auto is_exec_or_vcc = [](const Decoder::Operand& operand) {
		switch (operand.kind) {
			case Decoder::OperandKind::ExecLo:
			case Decoder::OperandKind::ExecHi:
			case Decoder::OperandKind::VccLo:
			case Decoder::OperandKind::VccHi: return true;
			default: return false;
		}
	};
	const auto lhs = ReadU32Pair(inst.src0);
	std::array<IR::U32, 2> result;
	if (unary) {
		result = {ir.BitwiseNot(lhs[0]), ir.BitwiseNot(lhs[1])};
	} else {
		const auto rhs = ReadU32Pair(inst.src1);
		for (uint32_t component = 0; component < 2u; component++) {
			auto value = ir.Emit(
			    bit_opcode, {lhs[component], negate_rhs ? IR::Value(ir.BitwiseNot(rhs[component]))
			                                            : IR::Value(rhs[component])});
			result[component] = negate_result ? ir.BitwiseNot(IR::U32(value)) : IR::U32(value);
		}
	}
	if (is_exec_or_vcc(inst.dst) || is_exec_or_vcc(inst.src0) ||
	    (inst.src_count > 1u && is_exec_or_vcc(inst.src1))) {
		WriteMask(inst.dst, invocation_result, result, true);
	} else {
		// Descriptor tracking reasons about each scalar word independently.
		auto mask_valid = ReadMaskValid(inst.src0);
		if (inst.src_count > 1u) {
			mask_valid = ir.LogicalAnd(mask_valid, ReadMaskValid(inst.src1));
		}
		WriteU32Pair(inst.dst, result);
		if (inst.dst.kind == Decoder::OperandKind::Sgpr) {
			const auto dst = static_cast<IR::ScalarReg>(inst.dst.reg);
			ir.SetThreadBitScalarReg(dst, invocation_result);
			ir.SetScalarMaskTag(dst, mask_valid);
		}
	}
	ir.SetScc(ir.INotEqual(ir.BitwiseOr(result[0], result[1]), IR::U32(IR::Value(0u))));
}

void Translator::SimpleInteger(const Decoder::Instruction& inst, IR::ValueOpcode opcode,
                               IR::Type type, bool reverse, bool mask_shift_count,
                               bool update_scc) {
	std::array<IR::Value, 3> args;
	for (uint32_t index = 0; index < inst.src_count; index++) {
		const auto arg_type = IR::ArgTypeOf(opcode, index);
		const auto& operand = SourceAt(inst, reverse && index < 2u ? 1u - index : index);
		args[index]         = ReadOperand(operand, arg_type == IR::Type::Void ? type : arg_type);
		if (opcode == IR::ValueOpcode::ShiftRightArithmetic64 && index == 0u &&
		    operand.kind == Decoder::OperandKind::LiteralConstant) {
			args[index] = ir.ConstructU64(
			    ReadU32(operand),
			    IR::U32(IR::Value((operand.value & 0x80000000u) ? 0xffffffffu : 0u)));
		}
		if (mask_shift_count && index == 1u) {
			args[index] = ir.BitwiseAnd(IR::U32(args[index]), IR::U32(IR::Value(31u)));
		}
	}
	IR::Value result;
	switch (inst.src_count) {
		case 1: result = ir.Emit(opcode, {args[0]}); break;
		case 2: result = ir.Emit(opcode, {args[0], args[1]}); break;
		case 3: result = ir.Emit(opcode, {args[0], args[1], args[2]}); break;
		default: EXIT("invalid simple integer source count: %u", inst.src_count);
	}
	WriteOperand(DestinationOperand(inst), result);
	if (update_scc) {
		if (IR::TypeOf(opcode) == IR::Type::U64) {
			ir.SetScc(
			    IR::U1(ir.Emit(IR::ValueOpcode::INotEqual64, {result, IR::Value(uint64_t {0})})));
		} else {
			ir.SetScc(ir.INotEqual(IR::U32(result), IR::U32(IR::Value(0u))));
		}
	}
}

// Signed 64-bit sources sign-extend literals; generic B64 operands zero-extend them.
IR::U64 Translator::ReadI64(const Decoder::Operand& operand) {
	return operand.kind == Decoder::OperandKind::LiteralConstant
	           ? ir.ConstructU64(
	                 ReadU32(operand),
	                 IR::U32(IR::Value((operand.value & 0x80000000u) ? 0xffffffffu : 0u)))
	           : ReadU64(operand);
}

void Translator::S_ASHR_I64(const Decoder::Instruction& inst) {
	const auto source = ReadI64(inst.src0);
	const auto result =
	    ir.Emit(IR::ValueOpcode::ShiftRightArithmetic64, {source, ReadU32(inst.src1)});
	WriteOperand(inst.dst, result);
	ir.SetScc(IR::U1(ir.Emit(IR::ValueOpcode::INotEqual64, {result, IR::Value(uint64_t {0})})));
}

void Translator::ComposedIntegerBinary(const Decoder::Instruction& inst, IR::ValueOpcode opcode,
                                       bool negate_rhs, bool negate_result, bool update_scc) {
	const auto lhs = ReadU32(inst.src0);
	auto       rhs = ReadU32(inst.src1);
	if (negate_rhs) {
		rhs = ir.BitwiseNot(rhs);
	}
	auto result = IR::U32(ir.Emit(opcode, {lhs, rhs}));
	if (negate_result) {
		result = ir.BitwiseNot(result);
	}
	WriteOperand(DestinationOperand(inst), result);
	if (update_scc) {
		ir.SetScc(ir.INotEqual(result, IR::U32(IR::Value(0u))));
	}
}

void Translator::Integer3(const Decoder::Instruction& inst, IR::ValueOpcode inner,
                          IR::ValueOpcode outer) {
	// Shift counts use their low five bits.
	const auto source = [&](const Decoder::Operand& operand, IR::ValueOpcode opcode) {
		const auto value = ReadU32(operand);
		if (opcode != IR::ValueOpcode::ShiftLeftLogical32) return value;
		return ir.BitwiseAnd(value, IR::U32(IR::Value(31u)));
	};
	const auto value = ir.Emit(inner, {ReadU32(inst.src0), source(inst.src1, inner)});
	WriteOperand(DestinationOperand(inst), ir.Emit(outer, {value, source(inst.src2, outer)}));
}

void Translator::S_FF_I32_B64(const Decoder::Instruction& inst, bool find_zero, bool from_msb,
                              bool sign) {
	auto source = ReadU32Pair(inst.src0);
	if (sign) {
		// A signed source sign-extends a literal; then bits equal to the sign become zero.
		if (inst.src0.kind == Decoder::OperandKind::LiteralConstant) {
			source[1] = ir.ShiftRightArithmetic(source[0], IR::U32(IR::Value(31u)));
		}
		const auto mask = ir.ShiftRightArithmetic(source[1], IR::U32(IR::Value(31u)));
		source          = {ir.BitwiseXor(source[0], mask), ir.BitwiseXor(source[1], mask)};
	}
	for (auto& word: source) {
		word = find_zero ? ir.BitwiseNot(word) : word;
	}
	if (from_msb) {
		// The leading bit index is the trailing bit index of the bit-reversed 64-bit value.
		source = {IR::U32(ir.Emit(IR::ValueOpcode::BitReverse32, {source[1]})),
		          IR::U32(ir.Emit(IR::ValueOpcode::BitReverse32, {source[0]}))};
	}
	// FindILsb returns ~0 for zero, so OR-ing 32 keeps a missing high bit at ~0 (-1).
	const auto low  = ir.Emit(IR::ValueOpcode::FindILsb32, {source[0]});
	const auto high = ir.BitwiseOr(IR::U32(ir.Emit(IR::ValueOpcode::FindILsb32, {source[1]})),
	                               IR::U32(IR::Value(32u)));
	WriteOperand(DestinationOperand(inst), ir.Emit(IR::ValueOpcode::UMin32, {low, high}));
}

void Translator::V_FFBH_32(const Decoder::Instruction& inst, bool sign) {
	const auto source = ReadU32(inst.src0);
	if (sign) {
		// Bits equal to the sign become zero; FindILsb of the reversed bits is ~0 when none.
		const auto bits =
		    ir.BitwiseXor(source, ir.ShiftRightArithmetic(source, IR::U32(IR::Value(31u))));
		const auto reversed = ir.Emit(IR::ValueOpcode::BitReverse32, {bits});
		WriteOperand(DestinationOperand(inst),
		             IR::U32(ir.Emit(IR::ValueOpcode::FindILsb32, {reversed})));
		return;
	}
	// ResourceTracking matches this 31 - FindUMsb32 form.
	const auto msb      = IR::U32(ir.Emit(IR::ValueOpcode::FindUMsb32, {source}));
	const auto position = ir.ISub(IR::U32(IR::Value(31u)), msb);
	const auto result   = ir.Select(ir.INotEqual(source, IR::U32(IR::Value(0u))), position,
	                                IR::U32(IR::Value(0xffffffffu)));
	WriteOperand(DestinationOperand(inst), result);
}

void Translator::Integer24(const Decoder::Instruction& inst, bool sign, bool addend, bool high) {
	const auto extract24 = [&](IR::U32 value) {
		return IR::U32(
		    ir.Emit(sign ? IR::ValueOpcode::BitFieldSExtract : IR::ValueOpcode::BitFieldUExtract,
		            {value, IR::Value(0u), IR::Value(24u)}));
	};
	const auto lhs    = extract24(ReadU32(inst.src0));
	const auto rhs    = extract24(ReadU32(inst.src1));
	const auto multiply = high ? (sign ? IR::ValueOpcode::SMulHi : IR::ValueOpcode::UMulHi)
	                           : IR::ValueOpcode::IMul32;
	auto result = IR::U32(ir.Emit(multiply, {lhs, rhs}));
	if (addend) {
		result = ir.IAdd(result, ReadU32(inst.src2));
	}
	WriteOperand(DestinationOperand(inst), result);
}

void Translator::V_MAD_U64_U32(const Decoder::Instruction& inst) {
	const auto lhs = ReadU32(inst.src0);
	const auto rhs = ReadU32(inst.src1);
	// Keep the 32x32 product in words: a native widening 64-bit multiply fails NVIDIA compilation
	// in large vertex shaders (Astro's Playroom). The 64-bit addition stays native.
	const auto product = ir.ConstructU64(
	    ir.IMul(lhs, rhs), IR::U32(ir.Emit(IR::ValueOpcode::UMulHi, {lhs, rhs})));
	const auto result  = ir.Emit(IR::ValueOpcode::IAdd64, {product, ReadU64(inst.src2)});
	WriteOperand(DestinationOperand(inst), result);
	if (inst.dst2.kind != Decoder::OperandKind::Null &&
	    inst.dst2.kind != Decoder::OperandKind::Unknown) {
		// The 32x32 product fits in 64 bits, so only the addition can carry.
		const auto carry = IR::U1(ir.Emit(IR::ValueOpcode::ULessThan64, {result, product}));
		WriteVectorMask(inst.dst2, carry);
	}
}

void Translator::V_MAD_I64_I32(const Decoder::Instruction& inst) {
	const auto lhs = ReadU32(inst.src0);
	const auto rhs = ReadU32(inst.src1);
	// In words for the same reason as V_MAD_U64_U32.
	const auto product_high = IR::U32(ir.Emit(IR::ValueOpcode::SMulHi, {lhs, rhs}));
	const auto product      = ir.ConstructU64(ir.IMul(lhs, rhs), product_high);
	const auto addend       = ReadI64(inst.src2);
	const auto result       = IR::U64(ir.Emit(IR::ValueOpcode::IAdd64, {product, addend}));
	WriteOperand(DestinationOperand(inst), result);
	if (inst.dst2.kind != Decoder::OperandKind::Null &&
	    inst.dst2.kind != Decoder::OperandKind::Unknown) {
		// Bit 64 of the signed sum: its true sign, the opposite of bit 63 after an overflow.
		const auto high     = ExtractU64(result)[1];
		const auto overflow = ir.BitwiseAnd(ir.BitwiseXor(product_high, high),
		                                    ir.BitwiseXor(ExtractU64(addend)[1], high));
		WriteVectorMask(inst.dst2, IR::U1(ir.Emit(IR::ValueOpcode::SLessThan32,
		                                          {ir.BitwiseXor(high, overflow), IR::Value(0u)})));
	}
}

void Translator::V_ADD_SUB_NC_I32(const Decoder::Instruction& inst, bool subtract) {
	const auto lhs    = ReadU32(inst.src0);
	const auto rhs    = ReadU32(inst.src1);
	auto       result = subtract ? ir.ISub(lhs, rhs) : ir.IAdd(lhs, rhs);
	if (inst.dst.clamp) {
		// The result's sign differs from src0's, and src1 pushed it that way.
		const auto toward   = subtract ? ir.BitwiseXor(lhs, rhs) : ir.BitwiseXor(rhs, result);
		const auto overflow = IR::U1(ir.Emit(
		    IR::ValueOpcode::SLessThan32,
		    {ir.BitwiseAnd(ir.BitwiseXor(lhs, result), toward), IR::Value(0u)}));
		const auto limit = ir.BitwiseXor(ir.ShiftRightArithmetic(lhs, IR::U32(IR::Value(31u))),
		                                 IR::U32(IR::Value(0x7fffffffu)));
		result = ir.Select(overflow, limit, result);
	}
	WriteOperand(DestinationOperand(inst), result);
}

void Translator::V_ADD_SUB_NC_U32(const Decoder::Instruction& inst, bool subtract, bool reverse) {
	const auto lhs    = ReadU32(reverse ? inst.src1 : inst.src0);
	const auto rhs    = ReadU32(reverse ? inst.src0 : inst.src1);
	auto       result = subtract ? ir.ISub(lhs, rhs) : ir.IAdd(lhs, rhs);
	if (inst.dst.clamp) {
		const auto overflow = IR::U1(ir.Emit(IR::ValueOpcode::ULessThan32,
		                                     {subtract ? lhs : result, subtract ? rhs : lhs}));
		result = ir.Select(overflow, IR::U32(IR::Value(subtract ? 0u : 0xffffffffu)), result);
	}
	WriteOperand(DestinationOperand(inst), result);
}

// The addend plus the products of the field_bits-wide fields of src0 and src1. Clamp saturates the exact
// sum: two 16-bit products alone can pass 32 bits, so it adds in 64 bits.
void Translator::IntegerDot(const Decoder::Instruction& inst, const Decoder::Operand& addend,
                            uint32_t field_bits, bool sign) {
	const auto zero  = IR::U32(IR::Value(0u));
	const auto shift = IR::U32(IR::Value(31u));
	const auto widen = [&](IR::U32 value) {
		return IR::Value(
		    ir.ConstructU64(value, sign ? ir.ShiftRightArithmetic(value, shift) : zero));
	};
	const auto field = [&](const Decoder::Operand& operand, uint32_t index) {
		if (field_bits == 16u) return ReadU16LaneAsU32(operand, index != 0u, sign);
		return IR::U32(ir.Emit(sign ? IR::ValueOpcode::BitFieldSExtract
		                            : IR::ValueOpcode::BitFieldUExtract,
		                       {ReadU32(operand), IR::Value(index * field_bits),
		                        IR::Value(field_bits)}));
	};
	auto      result = ReadU32(addend);
	IR::Value wide   = inst.dst.clamp ? widen(result) : IR::Value();
	for (uint32_t index = 0; index < 32u / field_bits; index++) {
		const auto product = ir.IMul(field(inst.src0, index), field(inst.src1, index));
		if (inst.dst.clamp) {
			wide = ir.Emit(IR::ValueOpcode::IAdd64, {wide, widen(product)});
		} else {
			result = ir.IAdd(result, product);
		}
	}
	if (inst.dst.clamp) {
		const auto [low, high] = ExtractU64(IR::U64(wide));
		const auto fits = ir.IEqual(high, sign ? ir.ShiftRightArithmetic(low, shift) : zero);
		const auto limit =
		    sign ? ir.BitwiseXor(ir.ShiftRightArithmetic(high, shift), IR::U32(IR::Value(0x7fffffffu)))
		         : IR::U32(IR::Value(0xffffffffu));
		result = ir.Select(fits, low, limit);
	}
	WriteOperand(DestinationOperand(inst), result);
}

// Sum of |lhs - rhs| over the field_bits-wide fields; masked skips fields whose rhs is zero.
IR::U32 Translator::PackedSad(IR::U32 lhs, IR::U32 rhs, uint32_t field_bits, bool masked) {
	IR::U32 sum(IR::Value(0u));
	for (uint32_t offset = 0; offset < 32u; offset += field_bits) {
		const auto field = [&](IR::U32 value) {
			return IR::U32(ir.Emit(IR::ValueOpcode::BitFieldUExtract,
			                       {value, IR::Value(offset), IR::Value(field_bits)}));
		};
		const auto reference  = field(rhs);
		const auto difference = IR::U32(ir.Emit(IR::ValueOpcode::IAbs32, {ir.ISub(field(lhs), reference)}));
		sum = ir.IAdd(sum, masked ? ir.Select(ir.INotEqual(reference, IR::U32(IR::Value(0u))),
		                                      difference, IR::U32(IR::Value(0u)))
		                          : difference);
	}
	return sum;
}

// sum + addend, wrapping at 32 (half: 16) bits, or saturating under clamp.
IR::U32 Translator::SadAccumulate(const Decoder::Instruction& inst, IR::U32 sum, IR::U32 addend,
                                  bool half) {
	const auto result = ir.IAdd(sum, addend);
	if (half) {
		return inst.dst.clamp ? IR::U32(ir.Emit(IR::ValueOpcode::UMin32, {result, IR::U32(IR::Value(0xffffu))}))
		                      : ir.BitwiseAnd(result, IR::U32(IR::Value(0xffffu)));
	}
	return inst.dst.clamp ? ir.Select(ir.ULessThan(result, sum), IR::U32(IR::Value(0xffffffffu)), result)
	                      : result;
}

void Translator::V_SAD_U32(const Decoder::Instruction& inst) {
	const auto lhs = ReadU32(inst.src0);
	const auto rhs = ReadU32(inst.src1);
	const auto lo  = IR::U32(ir.Emit(IR::ValueOpcode::UMin32, {lhs, rhs}));
	const auto hi  = IR::U32(ir.Emit(IR::ValueOpcode::UMax32, {lhs, rhs}));
	WriteOperand(DestinationOperand(inst), SadAccumulate(inst, ir.ISub(hi, lo), ReadU32(inst.src2), false));
}

// V_SAD_U8, V_SAD_HI_U8 (sum in the high half) and V_SAD_U16.
void Translator::V_SAD_PACKED(const Decoder::Instruction& inst, uint32_t field_bits,
                              uint32_t sum_shift) {
	auto sum = PackedSad(ReadU32(inst.src0), ReadU32(inst.src1), field_bits, false);
	if (sum_shift != 0u) {
		sum = ir.ShiftLeftLogical(sum, IR::U32(IR::Value(sum_shift)));
	}
	WriteOperand(DestinationOperand(inst), SadAccumulate(inst, sum, ReadU32(inst.src2), false));
}

void Translator::V_MSAD_U8(const Decoder::Instruction& inst) {
	// Bytes whose reference in src1 is zero do not contribute.
	const auto sum = PackedSad(ReadU32(inst.src0), ReadU32(inst.src1), 8u, true);
	WriteOperand(DestinationOperand(inst), SadAccumulate(inst, sum, ReadU32(inst.src2), false));
}

// Each byte is (src0 + src1 + bit 8i of src2) >> 1.
void Translator::V_LERP_U8(const Decoder::Instruction& inst) {
	const auto lhs      = ReadU32(inst.src0);
	const auto rhs      = ReadU32(inst.src1);
	const auto rounding = ReadU32(inst.src2);
	IR::U32    result(IR::Value(0u));
	for (uint32_t offset = 0; offset < 32u; offset += 8u) {
		const auto bits = [&](IR::U32 value, uint32_t count) {
			return IR::U32(ir.Emit(IR::ValueOpcode::BitFieldUExtract,
			                       {value, IR::Value(offset), IR::Value(count)}));
		};
		const auto sum = ir.IAdd(ir.IAdd(bits(lhs, 8u), bits(rhs, 8u)), bits(rounding, 1u));
		result = ir.BitwiseOr(result, ir.ShiftLeftLogical(ir.ShiftRightLogical(sum, IR::U32(IR::Value(1u))),
		                                                  IR::U32(IR::Value(offset))));
	}
	WriteOperand(DestinationOperand(inst), result);
}

// Four byte SADs of src1 against the 32-bit windows of the src0 pair at byte offsets 0..3, each
// added to its accumulator in src2: 16-bit packed pairs, or four dwords (wide).
void Translator::V_QSAD_U8(const Decoder::Instruction& inst, bool masked, bool wide) {
	const auto source      = ReadU32Pair(inst.src0);
	const auto reference   = ReadU32(inst.src1);
	const auto accumulator = ReadU32Pair(inst.src2);
	const auto sad         = [&](uint32_t shift) {
		auto window = source[0];
		if (shift != 0u) {
			window = ir.BitwiseOr(ir.ShiftRightLogical(source[0], IR::U32(IR::Value(shift))),
			                      ir.ShiftLeftLogical(source[1], IR::U32(IR::Value(32u - shift))));
		}
		return PackedSad(window, reference, 8u, masked);
	};
	const auto destination = DestinationOperand(inst);
	if (wide) {
		if (inst.src2.kind != Decoder::OperandKind::Sgpr && inst.src2.kind != Decoder::OperandKind::Vgpr) {
			EXIT("V_MQSAD_U32_U8 at pc 0x%08x needs register accumulators", inst.pc);
		}
		const auto accumulator_high = ReadU32Pair(OffsetOperand(inst.src2, 2u));
		WriteU32Pair(destination, {SadAccumulate(inst, sad(0u), accumulator[0], false),
		                           SadAccumulate(inst, sad(8u), accumulator[1], false)});
		WriteU32Pair(OffsetOperand(destination, 2u),
		             {SadAccumulate(inst, sad(16u), accumulator_high[0], false),
		              SadAccumulate(inst, sad(24u), accumulator_high[1], false)});
		return;
	}
	const auto packed = [&](IR::U32 addend, uint32_t shift) {
		const auto low  = SadAccumulate(inst, sad(shift), ir.BitwiseAnd(addend, IR::U32(IR::Value(0xffffu))), true);
		const auto high = SadAccumulate(inst, sad(shift + 8u),
		                                ir.ShiftRightLogical(addend, IR::U32(IR::Value(16u))), true);
		return ir.BitwiseOr(low, ir.ShiftLeftLogical(high, IR::U32(IR::Value(16u))));
	};
	WriteU32Pair(destination, {packed(accumulator[0], 0u), packed(accumulator[1], 16u)});
}

void Translator::S_BITSET_B32(const Decoder::Instruction& inst, bool set) {
	const auto offset = ir.BitwiseAnd(ReadU32(inst.src0), IR::U32(IR::Value(31u)));
	const auto bit    = ir.ShiftLeftLogical(IR::U32(IR::Value(1u)), offset);
	const auto old    = ReadU32(inst.dst);
	const auto result = set ? ir.BitwiseOr(old, bit) : ir.BitwiseAnd(old, ir.BitwiseNot(bit));
	WriteOperand(DestinationOperand(inst), result);
}

void Translator::S_BITSET_B64(const Decoder::Instruction& inst, bool set) {
	const auto offset    = ir.BitwiseAnd(ReadU32(inst.src0), IR::U32(IR::Value(63u)));
	const auto word_bit  = ir.BitwiseAnd(offset, IR::U32(IR::Value(31u)));
	const auto bit       = ir.ShiftLeftLogical(IR::U32(IR::Value(1u)), word_bit);
	const auto old       = ReadU32Pair(inst.dst);
	const auto low_value = set ? ir.BitwiseOr(old[0], bit)
	                           : ir.BitwiseAnd(old[0], ir.BitwiseNot(bit));
	const auto high_value = set ? ir.BitwiseOr(old[1], bit)
	                            : ir.BitwiseAnd(old[1], ir.BitwiseNot(bit));
	const auto high = IR::U1(ir.Emit(IR::ValueOpcode::UGreaterThanEqual32,
	                                {offset, IR::Value(32u)}));
	WriteU32Pair(inst.dst,
	             {ir.Select(high, old[0], low_value), ir.Select(high, high_value, old[1])});
}

void Translator::V_BCNT_U32_B32(const Decoder::Instruction& inst) {
	const auto count = IR::U32(ir.Emit(IR::ValueOpcode::BitCount32, {ReadU32(inst.src0)}));
	WriteOperand(DestinationOperand(inst), ir.IAdd(count, ReadU32(inst.src1)));
}

void Translator::V_MBCNT_U32_B32(const Decoder::Instruction& inst, bool low) {
	const auto lane  = IR::U32(ir.Emit(IR::ValueOpcode::LaneId));
	const auto local = ir.BitwiseAnd(lane, IR::U32(IR::Value(31u)));
	const auto below = RightMask32(local);
	const auto high_lane =
	    IR::U1(ir.Emit(IR::ValueOpcode::UGreaterThanEqual32, {lane, IR::Value(32u)}));
	const auto thread_mask = low ? ir.Select(high_lane, IR::U32(IR::Value(0xffffffffu)), below)
	                             : ir.Select(high_lane, below, IR::U32(IR::Value(0u)));
	const auto active      = ir.BitwiseAnd(ReadU32(inst.src0), thread_mask);
	const auto count       = IR::U32(ir.Emit(IR::ValueOpcode::BitCount32, {active}));
	WriteOperand(DestinationOperand(inst), ir.IAdd(count, ReadU32(inst.src1)));
}

void Translator::S_BITREPLICATE_B64_B32(const Decoder::Instruction& inst) {
	const auto replicate = [&](IR::U32 value) {
		auto bits = ir.BitwiseOr(value, ir.ShiftLeftLogical(value, IR::U32(IR::Value(8u))));
		bits      = ir.BitwiseAnd(bits, IR::U32(IR::Value(0x00ff00ffu)));
		bits      = ir.BitwiseOr(bits, ir.ShiftLeftLogical(bits, IR::U32(IR::Value(4u))));
		bits      = ir.BitwiseAnd(bits, IR::U32(IR::Value(0x0f0f0f0fu)));
		bits      = ir.BitwiseOr(bits, ir.ShiftLeftLogical(bits, IR::U32(IR::Value(2u))));
		bits      = ir.BitwiseAnd(bits, IR::U32(IR::Value(0x33333333u)));
		bits      = ir.BitwiseOr(bits, ir.ShiftLeftLogical(bits, IR::U32(IR::Value(1u))));
		bits      = ir.BitwiseAnd(bits, IR::U32(IR::Value(0x55555555u)));
		return ir.BitwiseOr(bits, ir.ShiftLeftLogical(bits, IR::U32(IR::Value(1u))));
	};
	const auto source = ReadU32(inst.src0);
	const auto low    = ir.BitwiseAnd(source, IR::U32(IR::Value(0xffffu)));
	const auto high   = ir.ShiftRightLogical(source, IR::U32(IR::Value(16u)));
	WriteOperand(DestinationOperand(inst), ir.ConstructU64(replicate(low), replicate(high)));
}

void Translator::S_QUADMASK(const Decoder::Instruction& inst, bool is64) {
	const auto compact = [&](IR::U32 value) {
		auto bits = ir.BitwiseOr(value, ir.ShiftRightLogical(value, IR::U32(IR::Value(1u))));
		bits      = ir.BitwiseOr(bits, ir.ShiftRightLogical(bits, IR::U32(IR::Value(2u))));
		bits      = ir.BitwiseAnd(bits, IR::U32(IR::Value(0x11111111u)));
		bits = ir.BitwiseAnd(ir.BitwiseOr(bits, ir.ShiftRightLogical(bits, IR::U32(IR::Value(3u)))),
		                     IR::U32(IR::Value(0x03030303u)));
		bits = ir.BitwiseAnd(ir.BitwiseOr(bits, ir.ShiftRightLogical(bits, IR::U32(IR::Value(6u)))),
		                     IR::U32(IR::Value(0x000f000fu)));
		return ir.BitwiseAnd(
		    ir.BitwiseOr(bits, ir.ShiftRightLogical(bits, IR::U32(IR::Value(12u)))),
		    IR::U32(IR::Value(0xffu)));
	};
	IR::U32 quads;
	if (is64) {
		const auto source = ReadU32Pair(inst.src0);
		quads = ir.BitwiseOr(
		    compact(source[0]), ir.ShiftLeftLogical(compact(source[1]), IR::U32(IR::Value(8u))));
		WriteOperand(DestinationOperand(inst), ir.ConstructU64(quads, IR::U32(IR::Value(0u))));
	} else {
		quads = compact(ReadU32(inst.src0));
		WriteOperand(DestinationOperand(inst), quads);
	}
	ir.SetScc(ir.INotEqual(quads, IR::U32(IR::Value(0u))));
}

void Translator::BFM_B32(const Decoder::Instruction& inst) {
	const auto count  = ir.BitwiseAnd(ReadU32(inst.src0), IR::U32(IR::Value(31u)));
	const auto offset = ir.BitwiseAnd(ReadU32(inst.src1), IR::U32(IR::Value(31u)));
	// Mask bits shifted past bit 31 are dropped.
	WriteOperand(DestinationOperand(inst), ir.ShiftLeftLogical(RightMask32(count), offset));
}

IR::U32 Translator::RightMask32(IR::U32 count) {
	return IR::U32(ir.Emit(IR::ValueOpcode::BitFieldInsert,
	                       {IR::Value(0u), IR::Value(0xffffffffu), IR::Value(0u), count}));
}

void Translator::S_BFM_B64(const Decoder::Instruction& inst) {
	const auto count  = ReadU32(inst.src0);
	const auto offset = ReadU32(inst.src1);
	const auto one    = IR::Value(uint64_t {1});
	const auto limit  = ir.Emit(IR::ValueOpcode::ShiftLeftLogical64, {one, count});
	const auto mask   = ir.Emit(IR::ValueOpcode::ISub64, {limit, one});
	const auto result = ir.Emit(IR::ValueOpcode::ShiftLeftLogical64, {mask, offset});
	WriteOperand(DestinationOperand(inst), result);
}

void Translator::S_BFE_U32(const Decoder::Instruction& inst, bool sign) {
	const auto source = ReadU32(inst.src0);
	const auto field  = ReadU32(inst.src1);
	const auto offset =
	    IR::U32(ir.Emit(IR::ValueOpcode::BitFieldUExtract, {field, IR::Value(0u), IR::Value(5u)}));
	const auto raw_count =
	    IR::U32(ir.Emit(IR::ValueOpcode::BitFieldUExtract, {field, IR::Value(16u), IR::Value(7u)}));
	const auto count = IR::U32(
	    ir.Emit(IR::ValueOpcode::UMin32, {raw_count, ir.ISub(IR::U32(IR::Value(32u)), offset)}));
	const auto opcode =
	    sign ? IR::ValueOpcode::BitFieldSExtract : IR::ValueOpcode::BitFieldUExtract;
	const auto result = IR::U32(ir.Emit(opcode, {source, offset, count}));
	WriteOperand(DestinationOperand(inst), result);
	ir.SetScc(ir.INotEqual(result, IR::U32(IR::Value(0u))));
}

void Translator::S_BFE_U64(const Decoder::Instruction& inst) {
	const auto source = ReadU64(inst.src0);
	const auto field  = ReadU32(inst.src1);
	const auto offset =
	    IR::U32(ir.Emit(IR::ValueOpcode::BitFieldUExtract, {field, IR::Value(0u), IR::Value(6u)}));
	const auto count =
	    IR::U32(ir.Emit(IR::ValueOpcode::BitFieldUExtract, {field, IR::Value(16u), IR::Value(7u)}));
	// The shift already clears bits past the source; widths of 64 and more keep every bit.
	const auto low_count = IR::U32(ir.Emit(IR::ValueOpcode::UMin32, {count, IR::Value(32u)}));
	const auto high_count =
	    IR::U32(ir.Emit(IR::ValueOpcode::UMin32, {ir.ISub(count, low_count), IR::Value(32u)}));
	const auto mask    = ir.ConstructU64(RightMask32(low_count), RightMask32(high_count));
	const auto shifted = IR::U64(ir.Emit(IR::ValueOpcode::ShiftRightLogical64, {source, offset}));
	const auto result  = ir.Emit(IR::ValueOpcode::BitwiseAnd64, {shifted, mask});
	WriteOperand(DestinationOperand(inst), result);
	ir.SetScc(IR::U1(ir.Emit(IR::ValueOpcode::INotEqual64, {result, IR::Value(uint64_t {0})})));
}

void Translator::S_BFE_I64(const Decoder::Instruction& inst) {
	const auto source = ReadI64(inst.src0);
	const auto field  = ReadU32(inst.src1);
	const auto offset =
	    IR::U32(ir.Emit(IR::ValueOpcode::BitFieldUExtract, {field, IR::Value(0u), IR::Value(6u)}));
	const auto count =
	    IR::U32(ir.Emit(IR::ValueOpcode::BitFieldUExtract, {field, IR::Value(16u), IR::Value(7u)}));
	const auto zero = IR::U32(IR::Value(0u));
	// Move the field's top bit to bit 63 and back. Widths of 64 and more keep every bit; the zero
	// width, whose shift would be 64, is masked out.
	const auto unused = ir.BitwiseAnd(
	    ir.ISub(IR::U32(IR::Value(64u)),
	            IR::U32(ir.Emit(IR::ValueOpcode::UMin32, {count, IR::Value(64u)}))),
	    IR::U32(IR::Value(63u)));
	const auto shifted = ir.Emit(IR::ValueOpcode::ShiftRightArithmetic64, {source, offset});
	const auto top     = ir.Emit(IR::ValueOpcode::ShiftLeftLogical64, {shifted, unused});
	const auto value   = ir.Emit(IR::ValueOpcode::ShiftRightArithmetic64, {top, unused});
	const auto keep    = ir.Select(ir.IEqual(count, zero), zero, IR::U32(IR::Value(0xffffffffu)));
	const auto result =
	    ir.Emit(IR::ValueOpcode::BitwiseAnd64, {value, ir.ConstructU64(keep, keep)});
	WriteOperand(DestinationOperand(inst), result);
	ir.SetScc(IR::U1(ir.Emit(IR::ValueOpcode::INotEqual64, {result, IR::Value(uint64_t {0})})));
}

void Translator::V_BFE_U32(const Decoder::Instruction& inst, bool sign) {
	const auto source    = ReadU32(inst.src0);
	const auto offset    = ir.BitwiseAnd(ReadU32(inst.src1), IR::U32(IR::Value(31u)));
	const auto raw_count = ir.BitwiseAnd(ReadU32(inst.src2), IR::U32(IR::Value(31u)));
	const auto count     = IR::U32(
	    ir.Emit(IR::ValueOpcode::UMin32, {raw_count, ir.ISub(IR::U32(IR::Value(32u)), offset)}));
	const auto opcode =
	    sign ? IR::ValueOpcode::BitFieldSExtract : IR::ValueOpcode::BitFieldUExtract;
	WriteOperand(DestinationOperand(inst), ir.Emit(opcode, {source, offset, count}));
}

void Translator::V_BFI_B32(const Decoder::Instruction& inst) {
	const auto bits   = ReadU32(inst.src0);
	const auto insert = ReadU32(inst.src1);
	const auto base   = ReadU32(inst.src2);
	const auto result =
	    ir.BitwiseOr(ir.BitwiseAnd(bits, insert), ir.BitwiseAnd(ir.BitwiseNot(bits), base));
	WriteOperand(DestinationOperand(inst), result);
}

void Translator::S_BITCMP_B32(const Decoder::Instruction& inst, bool expected) {
	const auto value  = ReadU32(inst.src0);
	const auto offset = ir.BitwiseAnd(ReadU32(inst.src1), IR::U32(IR::Value(31u)));
	const auto bit =
	    IR::U32(ir.Emit(IR::ValueOpcode::BitFieldUExtract, {value, offset, IR::Value(1u)}));
	ir.SetScc(ir.IEqual(bit, IR::U32(IR::Value(expected ? 1u : 0u))));
}

void Translator::S_BITCMP_B64(const Decoder::Instruction& inst, bool expected) {
	const auto value    = ReadU32Pair(inst.src0);
	const auto offset   = ir.BitwiseAnd(ReadU32(inst.src1), IR::U32(IR::Value(63u)));
	const auto word_bit = ir.BitwiseAnd(offset, IR::U32(IR::Value(31u)));
	const auto word =
	    ir.Select(ir.ULessThan(offset, IR::U32(IR::Value(32u))), value[0], value[1]);
	const auto bit =
	    IR::U32(ir.Emit(IR::ValueOpcode::BitFieldUExtract, {word, word_bit, IR::Value(1u)}));
	ir.SetScc(ir.IEqual(bit, IR::U32(IR::Value(expected ? 1u : 0u))));
}

void Translator::V_ALIGN_B32(const Decoder::Instruction& inst, bool byte_offset) {
	const auto hi = ReadU32(inst.src0);
	const auto lo = ReadU32(inst.src1);
	auto shift    = ir.BitwiseAnd(ReadU32(inst.src2), IR::U32(IR::Value(byte_offset ? 3u : 31u)));
	if (byte_offset) shift = ir.ShiftLeftLogical(shift, IR::U32(IR::Value(3u)));
	const auto lo_part = ir.ShiftRightLogical(lo, shift);
	const auto inverse =
	    ir.BitwiseAnd(ir.ISub(IR::U32(IR::Value(32u)), shift), IR::U32(IR::Value(31u)));
	const auto hi_part_raw = ir.ShiftLeftLogical(hi, inverse);
	const auto hi_part =
	    ir.Select(ir.INotEqual(shift, IR::U32(IR::Value(0u))), hi_part_raw, IR::U32(IR::Value(0u)));
	WriteOperand(DestinationOperand(inst), ir.BitwiseOr(lo_part, hi_part));
}

void Translator::V_PERM_B32(const Decoder::Instruction& inst) {
	const auto high      = ReadU32(inst.src0);
	const auto low       = ReadU32(inst.src1);
	const auto selectors = ReadU32(inst.src2);
	const auto imm       = [](uint32_t value) { return IR::U32(IR::Value(value)); };
	const auto extract   = [&](IR::ValueOpcode op, IR::U32 value, IR::U32 offset, uint32_t count) {
		return IR::U32(ir.Emit(op, {value, offset, imm(count)}));
	};
	// {high, low} holds bytes 7..0. Selectors 0-7 copy a byte, 8-11 replicate the top bit of
	// byte 1, 3, 5 or 7, 12 writes 0x00 and larger selectors write 0xff.
	const auto byte_at = [&](uint32_t i) {
		const auto sel  = extract(IR::ValueOpcode::BitFieldUExtract, selectors, imm(i * 8u), 8u);
		const auto byte = extract(IR::ValueOpcode::BitFieldUExtract,
		                          ir.Select(ir.ULessThan(sel, imm(4u)), low, high),
		                          ir.ShiftLeftLogical(ir.BitwiseAnd(sel, imm(3u)), imm(3u)), 8u);
		const auto sign = extract(
		    IR::ValueOpcode::BitFieldSExtract, ir.Select(ir.ULessThan(sel, imm(10u)), low, high),
		    ir.IAdd(ir.ShiftLeftLogical(ir.BitwiseAnd(sel, imm(1u)), imm(4u)), imm(15u)), 1u);
		const auto fill = ir.Select(ir.IEqual(sel, imm(12u)), imm(0u), imm(0xffu));
		const auto rest = ir.Select(ir.ULessThan(sel, imm(12u)), sign, fill);
		return ir.Select(ir.ULessThan(sel, imm(8u)), byte, rest);
	};
	// The inserts of bytes 1-3 overwrite bits 8-31, so byte 0 needs none.
	auto result = byte_at(0);
	for (uint32_t i = 1; i < 4; i++) {
		result = IR::U32(
		    ir.Emit(IR::ValueOpcode::BitFieldInsert, {result, byte_at(i), imm(i * 8u), imm(8u)}));
	}
	WriteOperand(DestinationOperand(inst), result);
}

void Translator::V_CNDMASK_B32(const Decoder::Instruction& inst) {
	const auto condition =
	    ReadMask(inst.src_count >= 3u ? inst.src2 : ConditionOperand(Decoder::OperandKind::VccLo));
	IR::Value result;
	if (inst.src0.negate || inst.src0.absolute || inst.src1.negate || inst.src1.absolute) {
		result =
		    ir.Emit(IR::ValueOpcode::SelectF32, {condition, ReadOperand(inst.src1, IR::Type::F32),
		                                         ReadOperand(inst.src0, IR::Type::F32)});
	} else {
		result = ir.Select(condition, ReadU32(inst.src1), ReadU32(inst.src0));
	}
	WriteOperand(DestinationOperand(inst), result);
}

void Translator::PackB16(const Decoder::Instruction& inst, bool high0, bool high1) {
	const auto lo        = high0 ? ir.ShiftRightLogical(ReadU32(inst.src0), IR::U32(IR::Value(16u)))
	                             : ReadU32(inst.src0);
	const auto hi        = high1 ? ir.ShiftRightLogical(ReadU32(inst.src1), IR::U32(IR::Value(16u)))
	                             : ReadU32(inst.src1);
	const auto result = PackU16Lanes(lo, hi);
	WriteOperand(DestinationOperand(inst), result);
}

} // namespace Libs::Graphics::ShaderRecompiler::Frontend
