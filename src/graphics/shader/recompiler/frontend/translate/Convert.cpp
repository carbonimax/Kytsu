#include "graphics/shader/recompiler/frontend/translate/Translator.h"

namespace Libs::Graphics::ShaderRecompiler::Frontend {

IR::F32 Translator::SelectF32(IR::U1 condition, IR::F32 true_value, IR::F32 false_value) {
	return IR::F32(ir.Emit(IR::ValueOpcode::SelectF32, {condition, true_value, false_value}));
}

void Translator::V_CVT_F32_UBYTE(const Decoder::Instruction& inst, uint32_t byte_index) {
	const auto source = ReadU32(SourceAt(inst, 0));
	const auto byte   = ir.Emit(IR::ValueOpcode::BitFieldUExtract,
	                            {source, IR::Value(byte_index * 8u), IR::Value(8u)});
	WriteOperand(DestinationOperand(inst), ir.Emit(IR::ValueOpcode::ConvertF32U32, {byte}));
}

void Translator::V_CVT_F32_U32(const Decoder::Instruction& inst) {
	WriteOperand(DestinationOperand(inst),
	             ir.Emit(IR::ValueOpcode::ConvertF32U32, {ReadU32(SourceAt(inst, 0))}));
}

void Translator::V_CVT_F32_I32(const Decoder::Instruction& inst) {
	WriteOperand(DestinationOperand(inst),
	             ir.Emit(IR::ValueOpcode::ConvertF32S32, {ReadU32(SourceAt(inst, 0))}));
}

void Translator::V_CVT_U32_F32(const Decoder::Instruction& inst) {
	const auto value = IR::F32(ReadOperand(SourceAt(inst, 0), IR::Type::F32));
	WriteOperand(DestinationOperand(inst), ir.Emit(IR::ValueOpcode::ConvertU32F32, {value}));
}

void Translator::V_CVT_I32_F32(const Decoder::Instruction& inst) {
	const auto value = IR::F32(ReadOperand(SourceAt(inst, 0), IR::Type::F32));
	WriteOperand(DestinationOperand(inst), ir.Emit(IR::ValueOpcode::ConvertS32F32, {value}));
}

void Translator::V_CVT_F16_F32(const Decoder::Instruction& inst) {
	WriteF16(DestinationOperand(inst), IR::F32(ReadOperand(SourceAt(inst, 0), IR::Type::F32)));
}

void Translator::V_CVT_F32_F16(const Decoder::Instruction& inst) {
	WriteOperand(DestinationOperand(inst), ReadF16AsF32(inst.src0));
}

void Translator::V_CVT_F16_16(const Decoder::Instruction& inst, bool signed_value) {
	const auto value = IR::F32(
	    ir.Emit(signed_value ? IR::ValueOpcode::ConvertF32S32 : IR::ValueOpcode::ConvertF32U32,
	            {ReadU16AsU32(inst.src0, signed_value)}));
	WriteF16(DestinationOperand(inst), value);
}

void Translator::V_CVT_16_F16(const Decoder::Instruction& inst, bool signed_value) {
	// The 32-bit conversion already saturates and maps NaN to zero.
	const auto converted = IR::U32(
	    ir.Emit(signed_value ? IR::ValueOpcode::ConvertS32F32 : IR::ValueOpcode::ConvertU32F32,
	            {ReadF16AsF32(inst.src0)}));
	Write16Bits(DestinationOperand(inst), Saturate16(converted, signed_value));
}

void Translator::V_CVT_RPI_I32_F32(const Decoder::Instruction& inst) {
	const auto source  = IR::F32(ReadOperand(SourceAt(inst, 0), IR::Type::F32));
	const auto biased  = IR::F32(ir.Emit(IR::ValueOpcode::FPAdd32, {source, IR::Value::F32(0.5f)}));
	const auto rounded = IR::F32(ir.Emit(IR::ValueOpcode::FPFloor32, {biased}));
	WriteOperand(DestinationOperand(inst), ir.Emit(IR::ValueOpcode::ConvertS32F32, {rounded}));
}

void Translator::V_CVT_FLR_I32_F32(const Decoder::Instruction& inst) {
	const auto source  = IR::F32(ReadOperand(SourceAt(inst, 0), IR::Type::F32));
	const auto rounded = IR::F32(ir.Emit(IR::ValueOpcode::FPFloor32, {source}));
	WriteOperand(DestinationOperand(inst), ir.Emit(IR::ValueOpcode::ConvertS32F32, {rounded}));
}

void Translator::V_FREXP_EXP_I32_F32(const Decoder::Instruction& inst) {
	const auto source = IR::F32(ReadOperand(SourceAt(inst, 0), IR::Type::F32));
	const auto bits   = ir.BitCastU32(source);
	const auto exponent =
	    IR::U32(ir.Emit(IR::ValueOpcode::BitFieldUExtract, {bits, IR::Value(23u), IR::Value(8u)}));
	const auto mantissa  = ir.BitwiseAnd(bits, IR::U32(IR::Value(0x007fffffu)));
	const auto normal    = ir.ISub(exponent, IR::U32(IR::Value(126u)));
	const auto msb       = IR::U32(ir.Emit(IR::ValueOpcode::FindUMsb32, {mantissa}));
	const auto subnormal = ir.ISub(msb, IR::U32(IR::Value(148u)));
	const auto denormal  = ir.Select(ir.INotEqual(mantissa, IR::U32(IR::Value(0u))), subnormal,
	                                 IR::U32(IR::Value(0u)));
	const auto finite =
	    ir.Select(ir.INotEqual(exponent, IR::U32(IR::Value(0xffu))),
	              ir.Select(ir.INotEqual(exponent, IR::U32(IR::Value(0u))), normal, denormal),
	              IR::U32(IR::Value(0u)));
	WriteOperand(DestinationOperand(inst), finite);
}

void Translator::V_FREXP_F16(const Decoder::Instruction& inst, bool mantissa_result) {
	const auto constant = [](uint32_t value) { return IR::U32(IR::Value(value)); };
	const auto bits     = ReadU16AsU32(inst.src0, false);
	const auto exponent = ir.BitwiseAnd(ir.ShiftRightLogical(bits, constant(10u)), constant(0x1fu));
	const auto mantissa = ir.BitwiseAnd(bits, constant(0x3ffu));
	const auto msb      = IR::U32(ir.Emit(IR::ValueOpcode::FindUMsb32, {mantissa}));
	const auto special  = ir.IEqual(exponent, constant(0x1fu));
	const auto denormal = ir.IEqual(exponent, constant(0u));
	const auto zero     = ir.IEqual(mantissa, constant(0u));
	IR::U32    result;
	if (mantissa_result) {
		// Zeros, infinities and NaNs pass through; the others get the exponent of 0.5.
		const auto fraction = ir.BitwiseAnd(
		    ir.ShiftLeftLogical(mantissa, ir.ISub(constant(10u), msb)), constant(0x3ffu));
		const auto finite =
		    ir.BitwiseOr(ir.BitwiseOr(ir.BitwiseAnd(bits, constant(0x8000u)), constant(0x3800u)),
		                 ir.Select(denormal, fraction, mantissa));
		result = ir.Select(ir.LogicalOr(special, ir.LogicalAnd(denormal, zero)), bits, finite);
	} else {
		const auto subnormal = ir.Select(zero, constant(0u), ir.ISub(msb, constant(23u)));
		result = ir.Select(special, constant(0u),
		                   ir.Select(denormal, subnormal, ir.ISub(exponent, constant(14u))));
	}
	Write16Bits(DestinationOperand(inst), result);
}

void Translator::V_FREXP_F64(const Decoder::Instruction& inst, bool mantissa_result) {
	// As C frexp: denormals are normalized, zero has exponent zero.
	const auto constant = [](uint32_t value) { return IR::U32(IR::Value(value)); };
	const auto source   = ir.Emit(IR::ValueOpcode::BitCastU64F64, {ReadOperand(inst.src0, IR::Type::F64)});
	const auto low      = ir.CompositeExtract(source, 0);
	const auto high     = ir.CompositeExtract(source, 1);
	const auto exponent = ir.BitwiseAnd(ir.ShiftRightLogical(high, constant(20u)), constant(0x7ffu));
	const auto fraction = ir.BitwiseAnd(high, constant(0xfffffu));
	const auto msb      = ir.Select(ir.IEqual(fraction, constant(0u)),
	                                IR::U32(ir.Emit(IR::ValueOpcode::FindUMsb32, {low})),
	                                ir.IAdd(IR::U32(ir.Emit(IR::ValueOpcode::FindUMsb32, {fraction})),
	                                        constant(32u)));
	const auto special  = ir.IEqual(exponent, constant(0x7ffu));
	const auto denormal = ir.IEqual(exponent, constant(0u));
	const auto zero     = ir.IEqual(ir.BitwiseOr(fraction, low), constant(0u));
	if (!mantissa_result) {
		const auto subnormal = ir.Select(zero, constant(0u), ir.ISub(msb, constant(1073u)));
		WriteOperand(DestinationOperand(inst),
		             ir.Select(special, constant(0u),
		                       ir.Select(denormal, subnormal, ir.ISub(exponent, constant(1022u)))));
		return;
	}
	// Zeros, infinities and NaNs pass through; the others get the exponent of 0.5.
	const auto shifted = ir.Emit(IR::ValueOpcode::ShiftLeftLogical64,
	                             {ir.ConstructU64(low, fraction), ir.ISub(constant(52u), msb)});
	const auto finite  = ir.BitwiseOr(
	    ir.BitwiseOr(ir.BitwiseAnd(high, constant(0x80000000u)), constant(0x3fe00000u)),
	    ir.Select(denormal, ir.BitwiseAnd(ir.CompositeExtract(shifted, 1), constant(0xfffffu)), fraction));
	const auto keep = ir.LogicalOr(special, ir.LogicalAnd(denormal, zero));
	WriteOperand(DestinationOperand(inst),
	             ir.ConstructU64(ir.Select(ir.LogicalAnd(denormal, ir.LogicalNot(zero)),
	                                       ir.CompositeExtract(shifted, 0), low),
	                             ir.Select(keep, high, finite)));
}

// Saturate to [-1, 1] or [0, 1], scale to the 16-bit range and round to nearest even. The product
// has up to 27 bits, too many for f32, so it is rounded as an integer.
IR::U32 Translator::NormalizeF16(const Decoder::Operand& operand, bool sign) {
	const auto constant = [](uint32_t value) { return IR::U32(IR::Value(value)); };
	const auto one      = constant(1u);
	const auto scale    = constant(sign ? 0x7fffu : 0xffffu);
	const auto bits     = ReadU16AsU32(operand, false);
	const auto exponent = ir.BitwiseAnd(ir.ShiftRightLogical(bits, constant(10u)), constant(0x1fu));
	const auto fraction = ir.BitwiseAnd(bits, constant(0x3ffu));
	const auto denormal = ir.IEqual(exponent, constant(0u));
	const auto mantissa =
	    ir.Select(denormal, fraction, ir.BitwiseOr(fraction, constant(0x400u)));
	// The value is mantissa * 2^(exponent - 25); from exponent 15 on it is at least one.
	const auto limited =
	    IR::U32(ir.Emit(IR::ValueOpcode::UMin32, {ir.Select(denormal, one, exponent), constant(15u)}));
	const auto shift   = ir.ISub(constant(25u), limited);
	const auto product = ir.IMul(mantissa, scale);
	const auto half    = ir.ShiftLeftLogical(one, ir.ISub(shift, one));
	const auto odd     = ir.BitwiseAnd(ir.ShiftRightLogical(product, shift), one);
	const auto rounded = ir.ShiftRightLogical(
	    ir.IAdd(ir.IAdd(product, ir.ISub(half, one)), odd), shift);
	const auto magnitude = ir.Select(ir.UGreaterThan(exponent, constant(14u)), scale, rounded);
	const auto negative  = ir.INotEqual(ir.BitwiseAnd(bits, constant(0x8000u)), constant(0u));
	const auto result    = ir.Select(
	    negative,
	    sign ? ir.BitwiseAnd(ir.ISub(constant(0u), magnitude), constant(0xffffu)) : constant(0u),
	    magnitude);
	const auto nan =
	    ir.UGreaterThan(ir.BitwiseAnd(bits, constant(0x7fffu)), constant(0x7c00u));
	return ir.Select(nan, constant(0u), result);
}

void Translator::V_CVT_NORM_F16(const Decoder::Instruction& inst, bool sign) {
	Write16Bits(DestinationOperand(inst), NormalizeF16(inst.src0, sign));
}

void Translator::V_CVT_PKNORM_F16(const Decoder::Instruction& inst, bool sign) {
	WriteOperand(DestinationOperand(inst),
	             PackU16Lanes(NormalizeF16(inst.src0, sign), NormalizeF16(inst.src1, sign)));
}

void Translator::V_CVT_OFF_F32_I4(const Decoder::Instruction& inst) {
	const auto nibble =
	    IR::U32(ir.Emit(IR::ValueOpcode::BitFieldSExtract,
	                    {ReadU32(SourceAt(inst, 0)), IR::Value(0u), IR::Value(4u)}));
	const auto value = IR::F32(ir.Emit(IR::ValueOpcode::ConvertF32S32, {nibble}));
	WriteOperand(DestinationOperand(inst),
	             ir.Emit(IR::ValueOpcode::FPMul32, {value, IR::Value::F32(1.0f / 16.0f)}));
}

void Translator::V_CVT_PKRTZ_F16_F32(const Decoder::Instruction& inst) {
	const auto lhs = ApplyF32ResultModifiers(
	    inst.dst, IR::F32(ReadOperand(SourceAt(inst, 0), IR::Type::F32)));
	const auto rhs = ApplyF32ResultModifiers(
	    inst.dst, IR::F32(ReadOperand(SourceAt(inst, 1), IR::Type::F32)));
	WriteOperand(DestinationOperand(inst), ir.Emit(IR::ValueOpcode::PackFloat2x16Rtz, {lhs, rhs}));
}

void Translator::V_CVT_PKNORM_F32(const Decoder::Instruction& inst, IR::ValueOpcode opcode) {
	const auto lhs  = ReadOperand(SourceAt(inst, 0), IR::Type::F32);
	const auto rhs  = ReadOperand(SourceAt(inst, 1), IR::Type::F32);
	const auto pair = ir.Emit(IR::ValueOpcode::CompositeConstructF32x2, {lhs, rhs});
	WriteOperand(DestinationOperand(inst), ir.Emit(opcode, {pair}));
}

void Translator::V_CVT_PK_U8_F32(const Decoder::Instruction& inst) {
	const auto source = IR::F32(ReadOperand(SourceAt(inst, 0), IR::Type::F32));
	const auto byte =
	    IR::U32(ir.Emit(IR::ValueOpcode::UMin32,
		                {ir.Emit(IR::ValueOpcode::ConvertU32F32, {source}), IR::Value(255u)}));
	const auto index  = ir.BitwiseAnd(ReadU32(SourceAt(inst, 1)), IR::U32(IR::Value(3u)));
	const auto shift  = ir.ShiftLeftLogical(index, IR::U32(IR::Value(3u)));
	WriteOperand(DestinationOperand(inst),
	             ir.Emit(IR::ValueOpcode::BitFieldInsert,
	                     {ReadU32(SourceAt(inst, 2)), byte, shift, IR::Value(8u)}));
}

void Translator::V_CVT_PK_16_32(const Decoder::Instruction& inst, bool signed_value) {
	WriteOperand(DestinationOperand(inst),
	             PackU16Lanes(Saturate16(ReadU32(inst.src0), signed_value),
	                          Saturate16(ReadU32(inst.src1), signed_value)));
}

void Translator::V_PACK_B32_F16(const Decoder::Instruction& inst) {
	WriteOperand(DestinationOperand(inst),
	             PackU16Lanes(Read16LaneBits(inst.src0, false), Read16LaneBits(inst.src1, false)));
}

IR::U32 Translator::PackU16Lanes(IR::U32 low, IR::U32 high) {
	// A zero high lane zero-extends; descriptor tracking bounds a mask, not a bitfield insert.
	if (high == IR::Value(0u)) return ir.BitwiseAnd(low, IR::U32(IR::Value(0xffffu)));
	return IR::U32(
	    ir.Emit(IR::ValueOpcode::BitFieldInsert, {low, high, IR::Value(16u), IR::Value(16u)}));
}

IR::U32 Translator::Saturate16(IR::U32 value, bool signed_value) {
	if (!signed_value) {
		return IR::U32(ir.Emit(IR::ValueOpcode::UMin32, {value, IR::Value(0xffffu)}));
	}
	const auto low = ir.Emit(IR::ValueOpcode::SMax32, {value, IR::Value(0xffff8000u)});
	return IR::U32(ir.Emit(IR::ValueOpcode::SMin32, {low, IR::Value(0x7fffu)}));
}

} // namespace Libs::Graphics::ShaderRecompiler::Frontend
