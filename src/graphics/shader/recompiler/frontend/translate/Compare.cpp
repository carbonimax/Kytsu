#include "graphics/shader/recompiler/frontend/translate/Translator.h"

#include <bit>
#include <utility>

namespace Libs::Graphics::ShaderRecompiler::Frontend {

void Translator::EmitCompareResult(const Decoder::Instruction& inst, IR::U1 value, bool scalar) {
	if (scalar) {
		ir.SetScc(value);
		return;
	}
	WriteVectorMask(inst.dst, value);
}

void Translator::EmitCompareConstant(const Decoder::Instruction& inst, bool value, bool scalar) {
	EmitCompareResult(inst, IR::U1(IR::Value(value)), scalar);
}

void Translator::EmitIntegerCompare(const Decoder::Instruction& inst, IR::ValueOpcode opcode,
                                    IR::Type type, bool scalar, bool swap_operands) {
	// The equality compares share their IR opcode with the unsigned ones.
	const bool signed_64 = opcode == IR::ValueOpcode::SLessThan64 ||
	                       opcode == IR::ValueOpcode::SLessThanEqual64 ||
	                       inst.opcode == Decoder::Opcode::V_CMP_EQ_I64 ||
	                       inst.opcode == Decoder::Opcode::V_CMPX_EQ_I64 ||
	                       inst.opcode == Decoder::Opcode::V_CMP_NE_I64 ||
	                       inst.opcode == Decoder::Opcode::V_CMPX_NE_I64;
	const auto read = [&](const Decoder::Operand& operand) {
		// RDNA2 expands signed 64-bit integer literals by sign extension.
		if (signed_64 && operand.kind == Decoder::OperandKind::LiteralConstant) {
			return IR::Value(static_cast<uint64_t>(
			    static_cast<int64_t>(std::bit_cast<int32_t>(operand.value))));
		}
		return ReadOperand(operand, type);
	};
	auto lhs = read(inst.src0);
	auto rhs = read(inst.src1);
	if (swap_operands) {
		std::swap(lhs, rhs);
	}
	EmitCompareResult(inst, IR::U1(ir.Emit(opcode, {lhs, rhs})), scalar);
}

void Translator::EmitInteger16Compare(const Decoder::Instruction& inst, IR::ValueOpcode opcode,
                                      bool signed_value) {
	const auto lhs = ReadU16AsU32(inst.src0, signed_value);
	const auto rhs = ReadU16AsU32(inst.src1, signed_value);
	EmitCompareResult(inst, IR::U1(ir.Emit(opcode, {lhs, rhs})), false);
}

void Translator::EmitFloatCompare(const Decoder::Instruction& inst, IR::ValueOpcode opcode,
                                  bool half) {
	const auto type = IR::ArgTypeOf(opcode, 0);
	const auto read = [&](const Decoder::Operand& operand) -> IR::Value {
		if (half) return ReadF16LaneAsF32(operand, false, ShaderFlushF16Inputs(float_mode));
		return ReadOperand(operand, type);
	};
	const bool flush_f32 = !half && type == IR::Type::F32 && program.stage == ShaderType::Compute &&
	                       (float_mode & 0x10u) == 0;
	const auto result = ir.Emit(opcode, {read(inst.src0), read(inst.src1)},
	                            IR::FPCompareFlags{.flush_input_denorms = flush_f32});
	EmitCompareResult(inst, IR::U1(result), false);
}

void Translator::EmitFloatOrderedCompare(const Decoder::Instruction& inst, bool ordered,
                                         IR::Type type) {
	const auto is_nan_op =
	    type == IR::Type::F64 ? IR::ValueOpcode::FPIsNan64 : IR::ValueOpcode::FPIsNan32;
	const auto is_nan = [&](const Decoder::Operand& operand) {
		const auto value =
		    type == IR::Type::F16 ? IR::Value(ReadF16AsF32(operand)) : ReadOperand(operand, type);
		return IR::U1(ir.Emit(is_nan_op, {value}));
	};
	const auto lhs       = is_nan(inst.src0);
	const auto unordered = ir.LogicalOr(lhs, is_nan(inst.src1));
	EmitCompareResult(inst, ordered ? ir.LogicalNot(unordered) : unordered, false);
}

void Translator::EmitFloatClassCompare(const Decoder::Instruction& inst, bool half) {
	const auto value = half ? IR::Value(Read16LaneBits(inst.src0, false))
	                        : ReadOperand(inst.src0, IR::Type::F32);
	const auto mask = half ? IR::Value(Read16LaneBits(inst.src1, false))
	                      : ReadOperand(inst.src1, IR::Type::U32);
	const auto opcode = half ? IR::ValueOpcode::FPCmpClass16 : IR::ValueOpcode::FPCmpClass32;
	EmitCompareResult(inst, IR::U1(ir.Emit(opcode, {value, mask})), false);
}

void Translator::EmitFloat64ClassCompare(const Decoder::Instruction& inst) {
	// An f32 of the same class carries the sign, the exponent kind and the quiet bit of the f64.
	const auto imm  = [](uint32_t value) { return IR::U32(IR::Value(value)); };
	const auto bits = ExtractU64(IR::U64(
	    ir.Emit(IR::ValueOpcode::BitCastU64F64, {ReadOperand(inst.src0, IR::Type::F64)})));
	const auto exponent = ir.BitwiseAnd(bits[1], imm(0x7ff00000u));
	const auto high     = ir.BitwiseAnd(bits[1], imm(0x000fffffu));
	const auto low      = ir.Select(ir.IEqual(bits[0], imm(0u)), imm(0u), imm(1u));
	const auto mantissa = ir.BitwiseOr(ir.ShiftLeftLogical(high, imm(3u)), low);
	const auto finite   = ir.Select(ir.IEqual(exponent, imm(0u)), mantissa, imm(0x3f800000u));
	const auto magnitude =
	    ir.Select(ir.IEqual(exponent, imm(0x7ff00000u)), ir.BitwiseOr(mantissa, imm(0x7f800000u)),
	              finite);
	const auto value =
	    ir.BitCastF32(ir.BitwiseOr(magnitude, ir.BitwiseAnd(bits[1], imm(0x80000000u))));
	EmitCompareResult(inst,
	                  IR::U1(ir.Emit(IR::ValueOpcode::FPCmpClass32,
	                                 {value, ReadOperand(inst.src1, IR::Type::U32)})),
	                  false);
}

} // namespace Libs::Graphics::ShaderRecompiler::Frontend
