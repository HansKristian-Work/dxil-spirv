/* Copyright (c) 2019-2025 Hans-Kristian Arntzen for Valve Corporation
 *
 * SPDX-License-Identifier: MIT
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
 * CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#include "opcodes/opcodes.hpp"
#include "dxil_ags.hpp"
#include "spirv_module.hpp"
#include "opcodes/converter_impl.hpp"
#include "dxil_common.hpp"
#include "dxil_sampling.hpp"
#include "dxil_buffer.hpp"
#include "logging.hpp"
#include <limits>

namespace dxil_spv
{
static bool emit_magic_ags_atomic_u64(Converter::Impl &impl, spv::Id image_id,
                                      spv::Op atomic_opcode, const llvm::CallInst *instruction)
{
	auto &builder = impl.builder();
	builder.addCapability(spv::CapabilityInt64Atomics);

	const auto &meta = impl.handle_to_resource_meta[image_id];

	spv::Id coords[3] = {};
	uint32_t num_coords_full = 0, num_coords = 0;

	if (meta.kind == DXIL::ResourceKind::StructuredBuffer)
		LOGE("RWStructuredBuffer not supported for AGS u64 atomics.\n");
	else if (meta.kind == DXIL::ResourceKind::TypedBuffer)
		LOGE("RWBuffer not supported for AGS u64 atomics.\n");

	if (meta.kind == DXIL::ResourceKind::RawBuffer)
	{
		bool requires_explicit_wrap =
				!impl.options.ssbo_wraps_32bit_before_robustness || meta.storage == spv::StorageClassUniformConstant ||
				(impl.options.instruction_instrumentation.enabled &&
				 impl.options.instruction_instrumentation.type == InstructionInstrumentationType::ExpectAssume);

		// AGS header only supports BAB.
		coords[0] = build_index_divider(impl, impl.ags.backdoor_instructions[0]->getOperand(5), 3, 1,
			requires_explicit_wrap);
		num_coords = 1;
		num_coords_full = 1;
	}
	else
	{
		if (!get_image_dimensions(impl, image_id, &num_coords_full, &num_coords))
			return false;

		if (num_coords_full > 3)
			return false;

		// The actual coordinates are stored in the backdoor instructions.
		for (uint32_t i = 0; i < num_coords_full; i++)
		{
			auto *coord_value = impl.ags.backdoor_instructions[i / 2]->getOperand(5 + (i & 1));
			coords[i] = impl.get_id_for_value(coord_value);
		}
	}

	spv::Id coord = impl.build_vector(builder.makeUintType(32), coords, num_coords_full);

	DXIL::ComponentType component_type;
	spv::Id counter_ptr_id = emit_atomic_access_chain(impl, meta, RawWidth::B64, image_id, coord, component_type);

	spv::Id u32s[2];
	u32s[0] = impl.get_id_for_value(impl.ags.backdoor_instructions[1]->getOperand(6));
	u32s[1] = impl.get_id_for_value(impl.ags.backdoor_instructions[2]->getOperand(5));
	spv::Id u32_vec = impl.build_vector(builder.makeUintType(32), u32s, 2);

	auto *bitcast_op = impl.allocate(spv::OpBitcast, impl.get_type_id(DXIL::ComponentType::U64, 1, 1));
	bitcast_op->add_id(u32_vec);
	impl.add(bitcast_op);

	auto *atomic_op = impl.allocate(atomic_opcode, impl.get_type_id(DXIL::ComponentType::U64, 1, 1));

	atomic_op->add_id(counter_ptr_id);
	atomic_op->add_id(builder.getAtomicDeviceScopeId());
	atomic_op->add_id(builder.makeUintConstant(0));
	atomic_op->add_id(bitcast_op->id);
	impl.add(atomic_op);

	bitcast_op = impl.allocate(spv::OpBitcast, impl.get_type_id(DXIL::ComponentType::U32, 1, 2));
	bitcast_op->add_id(atomic_op->id);
	impl.add(bitcast_op);

	for (unsigned i = 0; i < 2; i++)
	{
		auto *extract_op = impl.allocate(spv::OpCompositeExtract, impl.get_type_id(DXIL::ComponentType::U32, 1, 1));
		extract_op->add_id(bitcast_op->id);
		extract_op->add_literal(i);
		impl.add(extract_op);
		u32s[i] = extract_op->id;
	}

	// The backdoor instructions end up with the final result.
	impl.rewrite_value(impl.ags.backdoor_instructions[0], u32s[0]);
	impl.rewrite_value(impl.ags.backdoor_instructions[2], u32s[1]);
	impl.rewrite_value(instruction, u32s[1]);
	return true;
}

static spv::Id make_fp8_type(Converter::Impl &impl, bool load_store)
{
	if (impl.options.wmma_fp8)
		return impl.builder().makeFloatType(8, spv::FPEncodingFloat8E4M3EXT);
	else if (load_store)
		return impl.builder().makeUintType(8);
	else
		return impl.builder().makeFloatType(16);
}

static inline uint32_t get_type_data_format(uint32_t imm)
{
	return (imm >> AmdExtD3DShaderIntrinsicsWaveMatrixModifier_DataFormatFlagShift) &
	       AmdExtD3DShaderIntrinsicsWaveMatrixModifier_DataFormatFlagMask;
}

static inline uint32_t get_matrix_type(uint32_t imm)
{
	return (imm >> AmdExtD3DShaderIntrinsicsWaveMatrixModifier_MatrixTypeFlagShift) &
	       AmdExtD3DShaderIntrinsicsWaveMatrixModifier_MatrixTypeFlagMask;
}

static inline uint32_t get_matrix_shape(uint32_t imm)
{
	return (imm >> AmdExtD3DShaderIntrinsicsWaveMatrixModifier_ShapeShift) &
	       AmdExtD3DShaderIntrinsicsWaveMatrixModifier_ShapeMask;
}

static bool validate_convert_compatibility(uint32_t imm_a, uint32_t imm_b)
{
	// AGS opcodes allow conversion between types + transpositions.
	// Horrifying :(
	uint32_t shape_a = get_matrix_shape(imm_a);
	uint32_t shape_b = get_matrix_shape(imm_b);
	return shape_a == shape_b;
}

static spv::CooperativeMatrixUse convert_matrix_use(uint32_t use)
{
	switch (use)
	{
	case AmdExtD3DShaderIntrinsicsWaveMatrixType_A:
		return spv::CooperativeMatrixUseMatrixAKHR;
	case AmdExtD3DShaderIntrinsicsWaveMatrixType_B:
		return spv::CooperativeMatrixUseMatrixBKHR;
	case AmdExtD3DShaderIntrinsicsWaveMatrixType_Accumulator:
		return spv::CooperativeMatrixUseMatrixAccumulatorKHR;
	default:
		return spv::CooperativeMatrixUseMax;
	}
}

static spv::Id build_coopmat_type(Converter::Impl &impl, uint32_t immediate, bool load_store)
{
	auto &builder = impl.builder();

	uint32_t fmt = get_type_data_format(immediate);
	uint32_t type = get_matrix_type(immediate);
	uint32_t shape = get_matrix_shape(immediate);

	if (shape != AmdExtD3DShaderIntrinsicsWaveMatrixShape_16X16)
		return 0;

	spv::Id use;
	spv::Id scalar_type;
	auto spv_use = convert_matrix_use(type);

	switch (fmt)
	{
	case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F32:
		if (spv_use != spv::CooperativeMatrixUseMatrixAccumulatorKHR)
			return 0;
		scalar_type = builder.makeFloatType(32);
		break;

	case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16:
		scalar_type = builder.makeFloatType(16);
		break;

	case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8:
		scalar_type = make_fp8_type(impl, load_store);
		break;

	default:
		return 0;
	}

	use = builder.makeUintConstant(spv_use);
	spv::Id rows_cols = builder.makeUintConstant(16);
	return builder.makeCooperativeMatrixType(scalar_type, rows_cols, rows_cols, use);
}

static inline uint32_t get_matrix_io_channel(uint32_t imm)
{
	return (imm >> AmdExtD3DShaderIntrinsicsWaveMatrixInOut_ChannelShift) &
	       AmdExtD3DShaderIntrinsicsWaveMatrixInOut_ChannelMask;
}

static inline uint32_t get_matrix_io_register(uint32_t imm)
{
	return (imm >> AmdExtD3DShaderIntrinsicsWaveMatrixInOut_SecondRegFlagShift) &
	       AmdExtD3DShaderIntrinsicsWaveMatrixInOut_SecondRegFlagMask;
}

static inline uint32_t get_matrix_io_type(uint32_t imm)
{
	return (imm >> AmdExtD3DShaderIntrinsicsWaveMatrixInOut_MatRegTypeFlagShift) &
	       AmdExtD3DShaderIntrinsicsWaveMatrixInOut_MatRegTypeFlagMask;
}

static bool validate_wmma_io_registers(Converter::Impl &impl, uint32_t base_argument,
                                       AmdExtD3DShaderIntrinsicsWaveMatrixRegType reg_type,
                                       uint32_t phase, bool input_validation)
{
	if (reg_type == AmdExtD3DShaderIntrinsicsWaveMatrixRegType_RetVal_Reg && !input_validation)
	{
		// 8 outputs
		for (uint32_t i = 0; i < 8; i++)
		{
			uint32_t inst_index = base_argument + i;
			uint32_t imm = impl.ags.instructions[inst_index].immediate;
			uint32_t channel = get_matrix_io_channel(imm);
			uint32_t reg = get_matrix_io_register(imm);
			uint32_t type = get_matrix_io_type(imm);

			if (impl.ags.instructions[inst_index].phase != phase)
				return false;

			// Check for unexpected cases.
			if ((imm >> AmdExtD3DShaderIntrinsicsWaveMatrixModifier_MatrixTileShift) != 0)
				return false;
			if (type != reg_type)
				return false;
			if (channel != i % 4 || reg != i / 4)
				return false;
		}
	}
	else
	{
		spv::Id coopmat_id = impl.get_id_for_value(impl.ags.backdoor_instructions[base_argument]->getOperand(5));

		// If the matrix is PHI or loaded from alloca, we only check component mapping.
		bool all_phi_or_load = true;
		for (uint32_t i = 0; i < 4 && all_phi_or_load; i++)
		{
			uint32_t inst_index = base_argument + i;
			const auto *value0 = impl.ags.backdoor_instructions[inst_index]->getOperand(5);
			const auto *value1 = impl.ags.backdoor_instructions[inst_index]->getOperand(6);
			all_phi_or_load =
				(llvm::isa<llvm::PHINode>(value0) || llvm::isa<llvm::LoadInst>(value0)) &&
				(llvm::isa<llvm::PHINode>(value1) || llvm::isa<llvm::LoadInst>(value1));
		}

		// 4x2 inputs.
		for (uint32_t i = 0; i < 4; i++)
		{
			uint32_t inst_index = base_argument + i;
			const auto *value0 = impl.ags.backdoor_instructions[inst_index]->getOperand(5);
			const auto *value1 = impl.ags.backdoor_instructions[inst_index]->getOperand(6);
			auto itr0 = impl.ags.coopmat_component_mapping.find(value0);
			auto itr1 = impl.ags.coopmat_component_mapping.find(value1);

			if (impl.ags.instructions[inst_index].phase != phase)
				return false;

			// Don't accept any weird shuffle.
			if (itr0 == impl.ags.coopmat_component_mapping.end() || itr0->second.component != 2 * i + 0 ||
			    (!all_phi_or_load && impl.get_id_for_value(value0) != coopmat_id))
			{
				return false;
			}

			if (itr1 == impl.ags.coopmat_component_mapping.end() || itr1->second.component != 2 * i + 1 ||
			    (!all_phi_or_load && impl.get_id_for_value(value1) != coopmat_id))
			{
				return false;
			}

			uint32_t imm = impl.ags.instructions[inst_index].immediate;

			uint32_t channel = get_matrix_io_channel(imm);
			uint32_t reg = get_matrix_io_register(imm);
			uint32_t type = get_matrix_io_type(imm);

			// Check for unexpected cases.
			if ((imm >> AmdExtD3DShaderIntrinsicsWaveMatrixModifier_MatrixTileShift) != 0)
				return false;
			if (type != reg_type)
				return false;
			if (channel != i % 2 || reg != i / 2)
				return false;
		}
	}

	return true;
}

static bool emit_wmma_return_values(Converter::Impl &impl, spv::Id type_id, spv::Id id, uint32_t phase)
{
	if (!validate_wmma_io_registers(impl, impl.ags.num_instructions - 8,
	                                AmdExtD3DShaderIntrinsicsWaveMatrixRegType_RetVal_Reg,
	                                phase, false))
	{
		return false;
	}

	// Validate output register assignment.
	for (uint32_t i = 0; i < 8; i++)
	{
		uint32_t inst_index = impl.ags.num_instructions - 8 + i;
		auto *inst = impl.ags.backdoor_instructions[inst_index];
		if (id)
			impl.rewrite_value(inst, id);
		impl.ags.coopmat_component_mapping[inst] = { type_id, i };
	}

	return true;
}

static spv::Id emit_coopmat_transfer(Converter::Impl &impl, spv::Id v, uint32_t input_imm, uint32_t output_imm)
{
	spv::Id input_type = build_coopmat_type(impl, input_imm, false);
	spv::Id output_type = build_coopmat_type(impl, output_imm, false);

	spv::Id aux_types[3] = { input_type, output_type };
	spv::Id call_id = impl.spirv_module.get_helper_call_id(HelperCall::CoopMatTransfer, aux_types, 2);

	// RADV workaround. Should pass as value, but NIR aborts.
	spv::Id param = impl.create_variable(spv::StorageClassFunction, input_type);
	auto *store = impl.allocate(spv::OpStore);
	store->add_id(param);
	store->add_id(v);
	impl.add(store);

	auto *call = impl.allocate(spv::OpFunctionCall, output_type);
	call->add_id(call_id);
	call->add_id(param);
	impl.add(call);

	return call->id;
}

static spv::Id emit_coopmat_broken_saturation_fixup(Converter::Impl &impl, spv::Id v, spv::Id type_id)
{
	spv::Id call_id = impl.spirv_module.get_helper_call_id(HelperCall::CoopMatSaturationFixup, type_id);

	// RADV workaround. Should pass as value, but NIR aborts.
	spv::Id param = impl.create_variable(spv::StorageClassFunction, type_id);
	auto *store = impl.allocate(spv::OpStore);
	store->add_id(param);
	store->add_id(v);
	impl.add(store);

	auto *call = impl.allocate(spv::OpFunctionCall, type_id);
	call->add_id(call_id);
	call->add_id(param);
	impl.add(call);

	return call->id;
}

static spv::Id emit_coopmat_saturate_fp8(Converter::Impl &impl, spv::Id v, spv::Id type_id)
{
	spv::Id call_id = impl.spirv_module.get_helper_call_id(HelperCall::CoopMatSaturateFP8, type_id);

	// RADV workaround. Should pass as value, but NIR aborts.
	spv::Id param = impl.create_variable(spv::StorageClassFunction, type_id);
	auto *store = impl.allocate(spv::OpStore);
	store->add_id(param);
	store->add_id(v);
	impl.add(store);

	auto *call = impl.allocate(spv::OpFunctionCall, type_id);
	call->add_id(call_id);
	call->add_id(param);
	impl.add(call);

	return call->id;
}

static spv::Id emit_coopmat_transpose_with_convert(
    Converter::Impl &impl, spv::Id v, uint32_t input_imm, uint32_t output_imm, bool saturating)
{
	auto &builder = impl.builder();

	bool can_convert_use;
	if (impl.options.coopmat1.conversions ||
	    GlobalConfiguration::get().wmma_conv_hack ||
	    GlobalConfiguration::get().wmma_rdna3_workaround)
	{
		// Go out of spec if we explicitly enable that.
		can_convert_use = get_matrix_type(input_imm) != get_matrix_type(output_imm);
	}
	else
	{
		can_convert_use = get_matrix_type(input_imm) == AmdExtD3DShaderIntrinsicsWaveMatrixType_Accumulator &&
		                  get_matrix_type(output_imm) != AmdExtD3DShaderIntrinsicsWaveMatrixType_Accumulator;
	}

	if ((impl.options.coopmat1.conversions || impl.options.nv_cooperative_matrix2_conversions) && can_convert_use)
	{
		// We can only go from accumulator to non-accumulator in this path.
		// NV extension allows us to convert between matrix types without extra fuzz.
		// However, it "just werks" on RADV for now (with wmma_conv_hack enabled),
		// so skirt around the issue.
		spv::Op opcode;

		auto effective_input_fmt = get_type_data_format(input_imm);
		auto effective_output_fmt = get_type_data_format(output_imm);

		// On RDNA3, it's better to do any per-element operation in C matrix rather than A or B.
		if (!impl.options.wmma_fp8 &&
		    effective_output_fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8 &&
		    effective_input_fmt != AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8 && saturating &&
		    get_matrix_type(input_imm) == AmdExtD3DShaderIntrinsicsWaveMatrixType_Accumulator &&
		    get_matrix_type(output_imm) != AmdExtD3DShaderIntrinsicsWaveMatrixType_Accumulator)
		{
			uint32_t output_accum_imm = output_imm;
			output_accum_imm &= ~(
				AmdExtD3DShaderIntrinsicsWaveMatrixModifier_MatrixTypeFlagMask <<
				AmdExtD3DShaderIntrinsicsWaveMatrixModifier_MatrixTypeFlagShift);
			output_accum_imm |= AmdExtD3DShaderIntrinsicsWaveMatrixType_Accumulator <<
			                    AmdExtD3DShaderIntrinsicsWaveMatrixModifier_MatrixTypeFlagShift;

			auto *conv = impl.allocate(spv::OpFConvert, build_coopmat_type(impl, output_accum_imm, false));
			conv->add_id(v);
			impl.add(conv);

			v = emit_coopmat_saturate_fp8(impl, conv->id, build_coopmat_type(impl, output_accum_imm, false));

			effective_input_fmt = effective_output_fmt;
			saturating = false;
		}

		if (!impl.options.wmma_fp8)
		{
			if (effective_input_fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8)
				effective_input_fmt = AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16;
			if (effective_output_fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8)
				effective_output_fmt = AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16;
		}

		if (effective_input_fmt != effective_output_fmt)
		{
			switch (effective_input_fmt)
			{
			case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8:
			case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16:
			case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F32:
				break;

			default:
				// FSR4 only needs FP, don't care about all possible combinations yet.
				return 0;
			}

			switch (effective_output_fmt)
			{
			case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8:
			case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16:
			case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F32:
				break;

			default:
				// FSR4 only needs FP, don't care about all possible combinations yet.
				return 0;
			}

			opcode = spv::OpFConvert;
		}
		else if (impl.options.coopmat1.conversions)
		{
			opcode = spv::OpCooperativeMatrixConvertUseEXT;
		}
		else
		{
			opcode = spv::OpCooperativeMatrixConvertNV;
		}

		if (impl.options.coopmat1.conversions)
		{
			builder.addExtension("SPV_EXT_cooperative_matrix_maintenance1");
			builder.addCapability(spv::CapabilityCooperativeMatrixConversionsEXT);
		}
		else
		{
			builder.addExtension("SPV_NV_cooperative_matrix2");
			builder.addCapability(spv::CapabilityCooperativeMatrixConversionsNV);
		}

		auto *conv = impl.allocate(opcode, build_coopmat_type(impl, output_imm, false));
		conv->add_id(v);
		impl.add(conv);

		spv::Id id = conv->id;

		if (saturating)
		{
			if (impl.options.wmma_fp8 && opcode == spv::OpFConvert &&
			    get_type_data_format(output_imm) == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8)
			{
				impl.builder().addDecoration(id, spv::DecorationSaturatedToLargestFloat8NormalConversionEXT);
			}
			else if (get_type_data_format(output_imm) == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8 &&
			         get_type_data_format(input_imm) != AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8 &&
			         !impl.options.wmma_fp8)
			{
				id = emit_coopmat_saturate_fp8(impl, id, build_coopmat_type(impl, output_imm, false));
			}
		}

		return id;
	}

	return 0;
}

static spv::Id emit_coopmat_transpose(Converter::Impl &impl, spv::Id v, uint32_t input_imm, uint32_t output_imm)
{
	auto &builder = impl.builder();

	if (impl.options.wmma_fp8)
	{
		if (get_matrix_type(input_imm) != AmdExtD3DShaderIntrinsicsWaveMatrixType_A &&
		    get_matrix_type(output_imm) != AmdExtD3DShaderIntrinsicsWaveMatrixType_A &&
		    get_type_data_format(input_imm) == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8)
		{
			// It appears that in the cases we care about, layout of B and C are the same.
			// Just do element-wise copy here to avoid the bad roundtrip.
			// This assumption only seems to hold for FP8, but that's the only case we care about.
			return emit_coopmat_transfer(impl, v, input_imm, output_imm);
		}
	}

	if (!impl.ags.coopmat_transpose_scratch)
	{
		spv::Id lds_type_id = builder.makeUintType(32);
		uint32_t num_elements = 16 * 16;

		// Assume that the workgroup is aligned.
		uint32_t max_num_workgroups = impl.execution_mode_meta.workgroup_threads[0] *
		                              impl.execution_mode_meta.workgroup_threads[1] *
		                              impl.execution_mode_meta.workgroup_threads[2];

		if (impl.execution_mode_meta.wave_size_min)
			max_num_workgroups /= impl.execution_mode_meta.wave_size_min;
		else if (impl.options.subgroup_size.implementation_minimum)
			max_num_workgroups /= impl.options.subgroup_size.implementation_minimum;
		else
		{
			LOGE("Need LDS transpose, but there is no estimate for how large the LDS buffer needs to be.\n");
			return 0;
		}

		if (!max_num_workgroups)
		{
			LOGE("Invalid workgroup size.\n");
			return 0;
		}

		num_elements *= max_num_workgroups;

		lds_type_id = builder.makeArrayType(lds_type_id, builder.makeUintConstant(num_elements), 0);
		impl.ags.coopmat_transpose_scratch =
		    impl.create_variable(spv::StorageClassWorkgroup, lds_type_id, "LDSTransposeScratch");
	}

	if (get_type_data_format(input_imm) != get_type_data_format(output_imm))
		return 0;
	if (get_type_data_format(input_imm) == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F32)
		return 0;

	spv::Id subgroup_id_var = impl.spirv_module.get_builtin_shader_input(spv::BuiltInSubgroupId);
	auto *subgroup_id = impl.allocate(spv::OpLoad, builder.makeUintType(32));
	subgroup_id->add_id(subgroup_id_var);
	impl.add(subgroup_id);

	auto *index = impl.allocate(spv::OpIMul, builder.makeUintType(32));
	index->add_id(subgroup_id->id);
	index->add_id(builder.makeUintConstant(16 * 16));
	impl.add(index);

	auto *chain = impl.allocate(spv::OpInBoundsAccessChain,
	                            builder.makePointer(spv::StorageClassWorkgroup, builder.makeUintType(32)));
	chain->add_id(impl.ags.coopmat_transpose_scratch);
	chain->add_id(index->id);
	impl.add(chain);

	auto *barrier = impl.allocate(spv::OpControlBarrier);
	barrier->add_id(builder.makeUintConstant(spv::ScopeSubgroup));
	barrier->add_id(builder.makeUintConstant(spv::ScopeSubgroup));
	barrier->add_id(builder.getWorkgroupBarrierSemanticsId());
	impl.add(barrier);

	auto *store = impl.allocate(spv::OpCooperativeMatrixStoreKHR);
	store->add_id(chain->id);
	store->add_id(v);
	store->add_id(builder.makeUintConstant(spv::CooperativeMatrixLayoutColumnMajorKHR));
	store->add_id(builder.makeUintConstant(16));
	if (impl.execution_mode_meta.memory_model == spv::MemoryModelVulkan)
		store->add_literal(spv::MemoryAccessNonPrivatePointerMask);

	impl.add(store);

	barrier = impl.allocate(spv::OpControlBarrier);
	barrier->add_id(builder.makeUintConstant(spv::ScopeSubgroup));
	barrier->add_id(builder.makeUintConstant(spv::ScopeSubgroup));
	barrier->add_id(builder.getWorkgroupBarrierSemanticsId());
	impl.add(barrier);

	spv::Id output_type = build_coopmat_type(impl, output_imm, false);
	if (!output_type)
		return 0;

	auto *load = impl.allocate(spv::OpCooperativeMatrixLoadKHR, output_type);
	load->add_id(chain->id);
	load->add_id(builder.makeUintConstant(spv::CooperativeMatrixLayoutColumnMajorKHR));
	load->add_id(builder.makeUintConstant(16));
	if (impl.execution_mode_meta.memory_model == spv::MemoryModelVulkan)
		load->add_literal(spv::MemoryAccessNonPrivatePointerMask);
	impl.add(load);

	return load->id;
}

static spv::Id emit_fp8_to_fp16_coopmat(Converter::Impl &impl, spv::Id v, spv::CooperativeMatrixUse use)
{
	auto &builder = impl.builder();
	spv::Id rows_cols = builder.makeUintConstant(16);
	spv::Id u8_type = builder.makeCooperativeMatrixType(
		builder.makeUintType(8), rows_cols, rows_cols, builder.makeUintConstant(use));
	spv::Id f16_type = builder.makeCooperativeMatrixType(
		builder.makeFloatType(16), rows_cols, rows_cols, builder.makeUintConstant(use));

	spv::Id aux_types[2] = { u8_type, f16_type };
	spv::Id call_id = impl.spirv_module.get_helper_call_id(HelperCall::CoopMatFP8toFP16, aux_types, 2);

	// RADV workaround. Should pass as value, but NIR aborts.
	spv::Id param = impl.create_variable(spv::StorageClassFunction, u8_type);
	auto *store = impl.allocate(spv::OpStore);
	store->add_id(param);
	store->add_id(v);
	impl.add(store);

	auto *call = impl.allocate(spv::OpFunctionCall, f16_type);
	call->add_id(call_id);
	call->add_id(param);
	impl.add(call);

	return call->id;
}

static spv::Id emit_fp16_to_fp8_coopmat(Converter::Impl &impl, spv::Id v, spv::CooperativeMatrixUse use)
{
	auto &builder = impl.builder();
	spv::Id rows_cols = builder.makeUintConstant(16);
	spv::Id u8_type = builder.makeCooperativeMatrixType(
	    builder.makeUintType(8), rows_cols, rows_cols, builder.makeUintConstant(use));
	spv::Id f16_type = builder.makeCooperativeMatrixType(
	    builder.makeFloatType(16), rows_cols, rows_cols, builder.makeUintConstant(use));

	spv::Id aux_types[2] = { u8_type, f16_type };
	spv::Id call_id = impl.spirv_module.get_helper_call_id(HelperCall::CoopMatFP16toFP8, aux_types, 2);

	// RADV workaround. Should pass as value, but NIR aborts.
	spv::Id param = impl.create_variable(spv::StorageClassFunction, f16_type);
	auto *store = impl.allocate(spv::OpStore);
	store->add_id(param);
	store->add_id(v);
	impl.add(store);

	auto *call = impl.allocate(spv::OpFunctionCall, u8_type);
	call->add_id(call_id);
	call->add_id(param);
	impl.add(call);

	return call->id;
}

static bool emit_wmma_length(Converter::Impl &impl)
{
	auto &builder = impl.builder();

	uint32_t type_imm = impl.ags.instructions[0].immediate;
	uint32_t fmt = get_type_data_format(type_imm);

	spv::Id type_id = build_coopmat_type(impl, type_imm, false);
	if (type_id == 0)
		return false;

	spv::Id id = 0;

	auto *len = impl.allocate(spv::OpCooperativeMatrixLengthKHR, builder.makeUintType(32));
	len->add_id(type_id);
	impl.add(len);
	id = len->id;

	if (fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8)
	{
		// FP8 is tightly packed.
		auto *div = impl.allocate(spv::OpUDiv, builder.makeUintType(32));
		div->add_id(id);
		div->add_id(builder.makeUintConstant(4));
		impl.add(div);
		id = div->id;
	}

	impl.rewrite_value(impl.ags.backdoor_instructions[0], id);
	return true;
}

static spv::Id build_packed_fp8_to_fp16_vec4(Converter::Impl &impl, spv::Id packed_id)
{
	auto &builder = impl.builder();
	spv::Id u8_type = builder.makeUintType(8);
	spv::Id u8vec4_type = builder.makeVectorType(u8_type, 4);
	spv::Id i16_type = builder.makeIntType(16);
	spv::Id i16vec4_type = builder.makeVectorType(i16_type, 4);
	spv::Id f16_type = builder.makeFloatType(16);
	spv::Id f16vec4_type = builder.makeVectorType(f16_type, 4);

	auto *cast = impl.allocate(spv::OpBitcast, u8vec4_type);
	cast->add_id(packed_id);
	impl.add(cast);

	auto *sext = impl.allocate(spv::OpSConvert, i16vec4_type);
	sext->add_id(cast->id);
	impl.add(sext);

	auto *shift = impl.allocate(spv::OpShiftLeftLogical, i16vec4_type);
	shift->add_id(sext->id);
	shift->add_id(impl.build_splat_constant_vector(i16_type, builder.makeInt16Constant(7), 4));
	impl.add(shift);

	auto *mask = impl.allocate(spv::OpBitwiseAnd, i16vec4_type);
	mask->add_id(shift->id);
	mask->add_id(impl.build_splat_constant_vector(i16_type, builder.makeInt16Constant(int16_t(0xffff ^ 0x4000)), 4));
	impl.add(mask);

	auto *bitcast = impl.allocate(spv::OpBitcast, f16vec4_type);
	bitcast->add_id(mask->id);
	impl.add(bitcast);

	// Need post-scale to correctly deal with denorms.
	auto *mul = impl.allocate(spv::OpVectorTimesScalar, f16vec4_type);
	mul->add_id(bitcast->id);
	mul->add_id(builder.makeFloat16Constant(0x5c00 /* 256.0 */));
	impl.add(mul);

	return mul->id;
}

static bool emit_wmma_element_insert(Converter::Impl &impl)
{
	auto &builder = impl.builder();
	if (!validate_wmma_io_registers(impl, 0, AmdExtD3DShaderIntrinsicsWaveMatrixRegType_RetVal_Reg, 0, true))
		return false;

	uint32_t type_imm = impl.ags.instructions[4].immediate;
	uint32_t fmt = get_type_data_format(type_imm);
	spv::Id coop_type = build_coopmat_type(impl, type_imm, false);
	if (!coop_type)
		return false;

	const llvm::Value *elem = impl.ags.backdoor_instructions[4]->getOperand(5);
	spv::Id data_id = impl.get_id_for_value(impl.ags.backdoor_instructions[4]->getOperand(6));
	spv::Id id = 0;
	if (!impl.options.wmma_fp8 && fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8)
		data_id = build_packed_fp8_to_fp16_vec4(impl, data_id);

	if (const auto *const_e = llvm::dyn_cast<llvm::ConstantInt>(elem))
	{
		switch (fmt)
		{
		case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8:
		{
			// 8-bit elements are packed in AGS for some reason ...
			id = impl.get_id_for_value(impl.ags.backdoor_instructions[0]->getOperand(5));

			spv::Id cast_id = 0;
			if (impl.options.wmma_fp8)
			{
				auto *cast = impl.allocate(spv::OpBitcast, builder.makeVectorType(builder.makeUintType(8), 4));
				cast->add_id(data_id);
				impl.add(cast);
				cast_id = cast->id;
			}

			for (int i = 0; i < 4; i++)
			{
				auto *ext = impl.allocate(spv::OpCompositeExtract,
				                          impl.options.wmma_fp8 ? builder.makeUintType(8) : builder.makeFloatType(16));
				ext->add_id(cast_id ? cast_id : data_id);
				ext->add_literal(i);
				impl.add(ext);

				if (impl.options.wmma_fp8)
				{
					auto *bitcast = impl.allocate(spv::OpBitcast, make_fp8_type(impl, false));
					bitcast->add_id(ext->id);
					impl.add(bitcast);
					ext = bitcast;
				}

				auto *insert = impl.allocate(spv::OpCompositeInsert, coop_type);
				insert->add_id(ext->id);
				insert->add_id(id);
				insert->add_literal(4 * const_e->getUniqueInteger().getZExtValue() + i);
				impl.add(insert);
				id = insert->id;
			}

			break;
		}

		case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16:
		{
			auto *downcast = impl.allocate(spv::OpUConvert, builder.makeUintType(16));
			downcast->add_id(data_id);
			impl.add(downcast);

			auto *bitcast = impl.allocate(spv::OpBitcast, builder.makeFloatType(16));
			bitcast->add_id(downcast->id);
			impl.add(bitcast);

			auto *insert = impl.allocate(spv::OpCompositeInsert, coop_type);
			insert->add_id(bitcast->id);
			insert->add_id(impl.get_id_for_value(impl.ags.backdoor_instructions[0]->getOperand(5)));
			insert->add_literal(const_e->getUniqueInteger().getZExtValue());
			impl.add(insert);

			id = insert->id;
			break;
		}

		case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F32:
		{
			auto *bitcast = impl.allocate(spv::OpBitcast, builder.makeFloatType(16));
			bitcast->add_id(data_id);
			impl.add(bitcast);

			auto *insert = impl.allocate(spv::OpCompositeInsert, coop_type);
			insert->add_id(bitcast->id);
			insert->add_id(impl.get_id_for_value(impl.ags.backdoor_instructions[0]->getOperand(5)));
			insert->add_literal(const_e->getUniqueInteger().getZExtValue());
			impl.add(insert);

			id = insert->id;
			break;
		}

		default:
			LOGE("Unexpected type for element extract.\n");
			return false;
		}
	}
	else
	{
		spv::Id local_var = impl.create_variable(spv::StorageClassFunction, coop_type);
		auto *store = impl.allocate(spv::OpStore);
		store->add_id(local_var);
		store->add_id(impl.get_id_for_value(impl.ags.backdoor_instructions[0]->getOperand(5)));
		impl.add(store);

		switch (fmt)
		{
		case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8:
		{
			// 8-bit elements are packed in AGS for some reason ...
			spv::Id cast_id = 0;

			if (impl.options.wmma_fp8)
			{
				auto *cast = impl.allocate(spv::OpBitcast, builder.makeVectorType(builder.makeUintType(8), 4));
				cast->add_id(data_id);
				impl.add(cast);
				cast_id = cast->id;
			}

			auto *index4 = impl.allocate(spv::OpIMul, builder.makeUintType(32));
			index4->add_id(impl.get_id_for_value(elem));
			index4->add_id(builder.makeUintConstant(4));
			impl.add(index4);

			for (int i = 0; i < 4; i++)
			{
				auto *ext = impl.allocate(spv::OpCompositeExtract,
				                          impl.options.wmma_fp8 ? builder.makeUintType(8) : builder.makeFloatType(16));
				ext->add_id(cast_id ? cast_id : data_id);
				ext->add_literal(i);
				impl.add(ext);

				if (impl.options.wmma_fp8)
				{
					auto *bitcast = impl.allocate(spv::OpBitcast, make_fp8_type(impl, false));
					bitcast->add_id(ext->id);
					impl.add(bitcast);
					ext = bitcast;
				}

				auto *index = impl.allocate(spv::OpIAdd, builder.makeUintType(32));
				index->add_id(index4->id);
				index->add_id(builder.makeUintConstant(i));
				impl.add(index);

				auto *chain = impl.allocate(spv::OpInBoundsAccessChain,
				                            builder.makePointer(spv::StorageClassFunction, make_fp8_type(impl, false)));
				chain->add_id(local_var);
				chain->add_id(index->id);
				impl.add(chain);

				auto *store_elem = impl.allocate(spv::OpStore);
				store_elem->add_id(chain->id);
				store_elem->add_id(ext->id);
				impl.add(store_elem);
			}

			break;
		}

		case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16:
		{
			auto *downcast = impl.allocate(spv::OpUConvert, builder.makeUintType(16));
			downcast->add_id(data_id);
			impl.add(downcast);

			auto *bitcast = impl.allocate(spv::OpBitcast, builder.makeFloatType(16));
			bitcast->add_id(downcast->id);
			impl.add(bitcast);

			auto *chain = impl.allocate(spv::OpInBoundsAccessChain,
			                            builder.makePointer(spv::StorageClassFunction, builder.makeFloatType(16)));
			chain->add_id(local_var);
			chain->add_id(impl.get_id_for_value(elem));
			impl.add(chain);

			auto *store_elem = impl.allocate(spv::OpStore);
			store_elem->add_id(chain->id);
			store_elem->add_id(bitcast->id);
			impl.add(store_elem);
			break;
		}

		case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F32:
		{
			auto *bitcast = impl.allocate(spv::OpBitcast, builder.makeFloatType(32));
			bitcast->add_id(data_id);
			impl.add(bitcast);

			auto *chain = impl.allocate(spv::OpInBoundsAccessChain,
			                            builder.makePointer(spv::StorageClassFunction, builder.makeFloatType(32)));
			chain->add_id(local_var);
			chain->add_id(impl.get_id_for_value(elem));
			impl.add(chain);

			auto *store_elem = impl.allocate(spv::OpStore);
			store_elem->add_id(chain->id);
			store_elem->add_id(bitcast->id);
			impl.add(store_elem);
			break;
		}

		default:
			LOGE("Unexpected type for element extract.\n");
			return false;
		}

		auto *load = impl.allocate(spv::OpLoad, coop_type);
		load->add_id(local_var);
		impl.add(load);
		id = load->id;
	}

	return emit_wmma_return_values(impl, coop_type, id, 2);
}

static bool emit_wmma_element_extract(Converter::Impl &impl)
{
	auto &builder = impl.builder();
	if (!validate_wmma_io_registers(impl, 0, AmdExtD3DShaderIntrinsicsWaveMatrixRegType_RetVal_Reg, 0, true))
		return false;

	uint32_t type_imm = impl.ags.instructions[4].immediate;
	uint32_t fmt = get_type_data_format(type_imm);

	spv::Id coop_vec_id = impl.get_id_for_value(impl.ags.backdoor_instructions[0]->getOperand(5));
	const llvm::Value *elem = impl.ags.backdoor_instructions[4]->getOperand(5);
	spv::Id id = 0;

	// FSR4 doesn't need this, just don't bother if we emulate FP8 as FP16.
	if (!impl.options.wmma_fp8 && fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8)
		return false;

	if (const auto *const_e = llvm::dyn_cast<llvm::ConstantInt>(elem))
	{
		switch (fmt)
		{
		case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8:
		{
			// 8-bit elements are packed in AGS for some reason ...
			spv::Id elements[4];

			for (int i = 0; i < 4; i++)
			{
				auto *extract = impl.allocate(spv::OpCompositeExtract, make_fp8_type(impl, false));
				extract->add_id(coop_vec_id);
				extract->add_literal(4 * const_e->getUniqueInteger().getZExtValue() + i);
				impl.add(extract);
				elements[i] = extract->id;
			}

			spv::Id vec = impl.build_vector(make_fp8_type(impl, false), elements, 4);

			auto *bitcast = impl.allocate(spv::OpBitcast, builder.makeUintType(32));
			bitcast->add_id(vec);
			impl.add(bitcast);

			id = bitcast->id;
			break;
		}

		case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16:
		{
			auto *extract = impl.allocate(spv::OpCompositeExtract, builder.makeFloatType(16));
			extract->add_id(coop_vec_id);
			extract->add_literal(const_e->getUniqueInteger().getZExtValue());
			impl.add(extract);

			auto *bitcast = impl.allocate(spv::OpBitcast, builder.makeUintType(16));
			bitcast->add_id(extract->id);
			impl.add(bitcast);

			auto *upcast = impl.allocate(spv::OpUConvert, builder.makeUintType(32));
			upcast->add_id(bitcast->id);
			impl.add(upcast);

			id = upcast->id;
			break;
		}

		case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F32:
		{
			auto *extract = impl.allocate(spv::OpCompositeExtract, builder.makeFloatType(32));
			extract->add_id(coop_vec_id);
			extract->add_literal(const_e->getUniqueInteger().getZExtValue());
			impl.add(extract);

			auto *bitcast = impl.allocate(spv::OpBitcast, builder.makeUintType(32));
			bitcast->add_id(extract->id);
			impl.add(bitcast);

			id = bitcast->id;
			break;
		}

		default:
			LOGE("Unexpected type for element extract.\n");
			return false;
		}
	}
	else
	{
		spv::Id type_id = build_coopmat_type(impl, type_imm, false);
		if (!type_id)
			return false;

		spv::Id local_var = impl.create_variable(spv::StorageClassFunction, type_id);

		auto *store = impl.allocate(spv::OpStore);
		store->add_id(local_var);
		store->add_id(coop_vec_id);
		impl.add(store);

		switch (fmt)
		{
		case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8:
		{
			// 8-bit elements are packed in AGS for some reason ...
			spv::Id elements[4];

			auto *index4 = impl.allocate(spv::OpIMul, builder.makeUintType(32));
			index4->add_id(impl.get_id_for_value(elem));
			index4->add_id(builder.makeUintConstant(4));
			impl.add(index4);

			for (int i = 0; i < 4; i++)
			{
				auto *index = impl.allocate(spv::OpIAdd, builder.makeUintType(32));
				index->add_id(index4->id);
				index->add_id(builder.makeUintConstant(i));
				impl.add(index);

				auto *chain = impl.allocate(
					spv::OpInBoundsAccessChain,
					builder.makePointer(spv::StorageClassFunction, make_fp8_type(impl, false)));
				chain->add_id(local_var);
				chain->add_id(index->id);
				impl.add(chain);

				auto *load = impl.allocate(spv::OpLoad, make_fp8_type(impl, false));
				load->add_id(chain->id);
				impl.add(load);

				elements[i] = load->id;
			}

			spv::Id vec = impl.build_vector(make_fp8_type(impl, false), elements, 4);

			auto *bitcast = impl.allocate(spv::OpBitcast, builder.makeUintType(32));
			bitcast->add_id(vec);
			impl.add(bitcast);

			id = bitcast->id;
			break;
		}

		case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16:
		{
			auto *chain = impl.allocate(
				spv::OpInBoundsAccessChain,
				builder.makePointer(spv::StorageClassFunction, builder.makeFloatType(16)));
			chain->add_id(local_var);
			chain->add_id(impl.get_id_for_value(elem));
			impl.add(chain);

			auto *load = impl.allocate(spv::OpLoad, builder.makeFloatType(16));
			load->add_id(chain->id);
			impl.add(load);

			auto *bitcast = impl.allocate(spv::OpBitcast, builder.makeUintType(16));
			bitcast->add_id(load->id);
			impl.add(bitcast);

			auto *upcast = impl.allocate(spv::OpUConvert, builder.makeUintType(32));
			upcast->add_id(bitcast->id);
			impl.add(upcast);

			id = upcast->id;
			break;
		}

		case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F32:
		{
			auto *chain = impl.allocate(
				spv::OpInBoundsAccessChain,
				builder.makePointer(spv::StorageClassFunction, builder.makeFloatType(32)));
			chain->add_id(local_var);
			chain->add_id(impl.get_id_for_value(elem));
			impl.add(chain);

			auto *load = impl.allocate(spv::OpLoad, builder.makeFloatType(32));
			load->add_id(chain->id);
			impl.add(load);

			auto *bitcast = impl.allocate(spv::OpBitcast, builder.makeUintType(32));
			bitcast->add_id(load->id);
			impl.add(bitcast);

			id = bitcast->id;
			break;
		}

		default:
			LOGE("Unexpected type for element extract.\n");
			return false;
		}
	}

	impl.rewrite_value(impl.ags.backdoor_instructions[4], id);
	return true;
}

static bool emit_wmma_fill(Converter::Impl &impl)
{
	auto &builder = impl.builder();

	const auto *v = impl.ags.backdoor_instructions[0]->getOperand(5);

	uint32_t type_imm = impl.ags.instructions[0].immediate;
	uint32_t fmt = get_type_data_format(type_imm);
	spv::Id type = build_coopmat_type(impl, type_imm, false);
	spv::Id id;

	if (const auto *const_v = llvm::dyn_cast<llvm::ConstantInt>(v))
	{
		switch (fmt)
		{
		case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8:
			if (impl.options.wmma_fp8)
			{
				id = builder.makeFloat8Constant(const_v->getUniqueInteger().getZExtValue(),
				                                spv::FPEncodingFloat8E4M3EXT);
			}
			else if (const_v->getUniqueInteger().getZExtValue() == 0)
			{
				// Trivial
				id = builder.makeFloat16Constant(0);
			}
			else
			{
				// Not needed by FSR4.
				return false;
			}
			break;

		case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16:
			id = builder.makeFloat16Constant(const_v->getUniqueInteger().getZExtValue());
			break;

		case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F32:
		{
			union { float f32; uint32_t u32; } u;
			u.u32 = const_v->getUniqueInteger().getZExtValue();
			id = builder.makeFloatConstant(u.f32);
			break;
		}

		default:
			LOGE("Unsupported WMMA Fill format.\n");
			return false;
		}

		id = builder.makeCompositeConstant(type, { id });
	}
	else
	{
		id = impl.get_id_for_value(v);

		switch (fmt)
		{
		case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8:
		{
			auto *narrow = impl.allocate(spv::OpUConvert, builder.makeUintType(8));
			narrow->add_id(id);
			impl.add(narrow);
			id = narrow->id;

			if (impl.options.wmma_fp8)
			{
				auto *bitcast = impl.allocate(spv::OpBitcast, make_fp8_type(impl, false));
				bitcast->add_id(id);
				impl.add(bitcast);
				id = bitcast->id;
			}
			else
			{
				// Not needed by FSR4.
				return false;
			}

			break;
		}

		case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16:
		{
			auto *narrow = impl.allocate(spv::OpUConvert, builder.makeUintType(16));
			narrow->add_id(id);
			impl.add(narrow);

			auto *bitcast = impl.allocate(spv::OpBitcast, builder.makeFloatType(16));
			bitcast->add_id(narrow->id);
			impl.add(bitcast);

			id = bitcast->id;
			break;
		}

		case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F32:
		{
			auto *bitcast = impl.allocate(spv::OpBitcast, builder.makeFloatType(32));
			bitcast->add_id(id);
			impl.add(bitcast);

			id = bitcast->id;
			break;
		}

		default:
			LOGE("Unsupported WMMA Fill format.\n");
			return false;
		}

		// Cooperative matrices are implicitly splatted.
		auto *splat = impl.allocate(spv::OpCompositeConstruct, type);
		splat->add_id(id);
		impl.add(splat);

		id = splat->id;
	}

	if (!emit_wmma_return_values(impl, type, id, 1))
	{
		LOGE("Failed to emit WMMA return values.\n");
		return false;
	}

	return true;
}

static bool emit_wmma_element_wise_arith(Converter::Impl &impl)
{
	if (impl.ags.instructions[8].phase != 1)
		return false;

	if (!validate_wmma_io_registers(impl, 0, AmdExtD3DShaderIntrinsicsWaveMatrixRegType_A_TempReg, 0, true))
		return false;
	if (!validate_wmma_io_registers(impl, 4, AmdExtD3DShaderIntrinsicsWaveMatrixRegType_B_TempReg, 0, true))
		return false;

	uint32_t type_imm = impl.ags.instructions[8].immediate;
	spv::Id type = build_coopmat_type(impl, type_imm, false);

	spv::Id a = impl.get_id_for_value(impl.ags.backdoor_instructions[0]->getOperand(5));
	spv::Id b = impl.get_id_for_value(impl.ags.backdoor_instructions[4]->getOperand(5));
	spv::Op op;

	uint32_t float_op = 0;

	if (!get_constant_operand(impl.ags.backdoor_instructions[8], 6, &float_op) || float_op != 0)
		return false;

	if (!get_constant_operand(impl.ags.backdoor_instructions[8], 5, &float_op))
		return false;

	switch (float_op)
	{
	case AmdExtD3DShaderIntrinsicsMatrixElementWiseOp_Add:
		op = spv::OpFAdd;
		break;

	case AmdExtD3DShaderIntrinsicsMatrixElementWiseOp_Sub:
		op = spv::OpFSub;
		break;

	case AmdExtD3DShaderIntrinsicsMatrixElementWiseOp_Mul:
		op = spv::OpFMul;
		break;

	case AmdExtD3DShaderIntrinsicsMatrixElementWiseOp_Div:
		op = spv::OpFDiv;
		break;

	case AmdExtD3DShaderIntrinsicsMatrixElementWiseOp_Times:
		// AMD implements this as constant 0 apparently.
		// It's not used, so just implement it as we'd expect.
		op = spv::OpFMul;
		break;

	default:
		return false;
	}

	auto *arith_op = impl.allocate(op, type);
	arith_op->add_id(a);
	arith_op->add_id(b);
	impl.add(arith_op);

	if (!emit_wmma_return_values(impl, type, arith_op->id, 2))
	{
		LOGE("Failed to emit WMMA return values.\n");
		return false;
	}

	return true;
}

static bool emit_float8_conversion(Converter::Impl &impl)
{
	auto &builder = impl.builder();
	uint32_t convert_op = (impl.ags.instructions[0].immediate >> AmdExtD3DShaderIntrinsicsFloat8Conversion_CvtOpShift) &
	                      AmdExtD3DShaderIntrinsicsFloat8Conversion_CvtOpMask;
	bool saturate = ((impl.ags.instructions[0].immediate >> AmdExtD3DShaderIntrinsicsFloat8Conversion_SatShift) &
	                 AmdExtD3DShaderIntrinsicsFloat8Conversion_SatMask) != 0;

	bool is_bfloat = false;

	uint32_t dummy_value;
	if (!get_constant_operand(impl.ags.backdoor_instructions[0], 6, &dummy_value) || dummy_value != 0)
		return false;

	switch (convert_op)
	{
	case AmdExtD3DShaderIntrinsicsFloat8CvtOp_F32_2_BF8:
		is_bfloat = true;
		// fallthrough
	case AmdExtD3DShaderIntrinsicsFloat8CvtOp_F32_2_FP8:
	{
		if (impl.options.wmma_fp8)
		{
			builder.addExtension("SPV_EXT_float8");
			builder.addCapability(spv::CapabilityFloat8EXT);
			builder.addCapability(spv::CapabilityInt8);

			auto *bitcast = impl.allocate(spv::OpBitcast, builder.makeFloatType(32));
			bitcast->add_id(impl.get_id_for_value(impl.ags.backdoor_instructions[0]->getOperand(5)));
			impl.add(bitcast);

			auto *conv = impl.allocate(spv::OpFConvert,
			                           builder.makeFloatType(
				                           8, is_bfloat ? spv::FPEncodingFloat8E5M2EXT : spv::FPEncodingFloat8E4M3EXT));
			conv->add_id(bitcast->id);
			impl.add(conv);

			if (saturate)
				builder.addDecoration(conv->id, spv::DecorationSaturatedToLargestFloat8NormalConversionEXT);

			bitcast = impl.allocate(spv::OpBitcast, builder.makeUintType(8));
			bitcast->add_id(conv->id);
			impl.add(bitcast);

			auto *ext = impl.allocate(spv::OpUConvert, impl.ags.backdoor_instructions[0]);
			ext->add_id(bitcast->id);
			impl.add(ext);
		}
		else
		{
			// Not used in the wild, so don't care about emulating it.
			if (is_bfloat)
				return false;

			spv::Id val_id = impl.get_id_for_value(impl.ags.backdoor_instructions[0]->getOperand(5));
			auto *f32_val = impl.allocate(spv::OpBitcast, builder.makeFloatType(32));
			f32_val->add_id(val_id);
			impl.add(f32_val);

			spv::Id glsl450 = builder.import("GLSL.std.450");

			// Always saturate. We don't deal with inf/nan in emulation.
			auto *clamped = impl.allocate(spv::OpExtInst, builder.makeFloatType(32));
			clamped->add_id(glsl450);
			clamped->add_literal(GLSLstd450NClamp);
			clamped->add_id(f32_val->id);
			clamped->add_id(builder.makeFloatConstant(-448.0f));
			clamped->add_id(builder.makeFloatConstant(448.0f));
			impl.add(clamped);

			spv::Id f16_type = builder.makeFloatType(16);
			spv::Id u8_type = builder.makeUintType(8);

			auto *f16_val = impl.allocate(spv::OpFConvert, f16_type);
			f16_val->add_id(clamped->id);
			impl.add(f16_val);

			spv::Id type_ids[] = { u8_type, f16_type };
			spv::Id helper_id = impl.spirv_module.get_helper_call_id(HelperCall::ScalarFP16toFP8, type_ids, 2);
			auto *conv = impl.allocate(spv::OpFunctionCall, u8_type);
			conv->add_id(helper_id);
			conv->add_id(f16_val->id);
			impl.add(conv);

			auto *upcast = impl.allocate(spv::OpUConvert, impl.ags.backdoor_instructions[0]);
			upcast->add_id(conv->id);
			impl.add(upcast);
		}
		break;
	}

	case AmdExtD3DShaderIntrinsicsFloat8CvtOp_BF8_2_F32:
		is_bfloat = true;
		// fallthrough
	case AmdExtD3DShaderIntrinsicsFloat8CvtOp_FP8_2_F32:
	{
		if (impl.options.wmma_fp8)
		{
			builder.addExtension("SPV_EXT_float8");
			builder.addCapability(spv::CapabilityFloat8EXT);
			builder.addCapability(spv::CapabilityInt8);

			auto *trunc = impl.allocate(spv::OpUConvert, builder.makeUintType(8));
			trunc->add_id(impl.get_id_for_value(impl.ags.backdoor_instructions[0]->getOperand(5)));
			impl.add(trunc);

			auto *bitcast =
					impl.allocate(spv::OpBitcast,
					              builder.makeFloatType(
						              8, is_bfloat ? spv::FPEncodingFloat8E5M2EXT : spv::FPEncodingFloat8E4M3EXT));
			bitcast->add_id(trunc->id);
			impl.add(bitcast);

			auto *conv = impl.allocate(spv::OpFConvert, builder.makeFloatType(32));
			conv->add_id(bitcast->id);
			impl.add(conv);

			bitcast = impl.allocate(spv::OpBitcast, impl.ags.backdoor_instructions[0]);
			bitcast->add_id(conv->id);
			impl.add(bitcast);
		}
		else
		{
			// Not used in the wild, so don't care about emulating it.
			if (is_bfloat)
				return false;

			spv::Id f16_type = builder.makeFloatType(16);
			spv::Id u8_type = builder.makeUintType(8);

			spv::Id raw_u32 = impl.get_id_for_value(impl.ags.backdoor_instructions[0]->getOperand(5));
			auto *u8_val = impl.allocate(spv::OpUConvert, u8_type);
			u8_val->add_id(raw_u32);
			impl.add(u8_val);

			spv::Id type_ids[] = { u8_type, f16_type };
			spv::Id helper_id = impl.spirv_module.get_helper_call_id(HelperCall::ScalarFP8toFP16, type_ids, 2);
			auto *conv = impl.allocate(spv::OpFunctionCall, f16_type);
			conv->add_id(helper_id);
			conv->add_id(u8_val->id);
			impl.add(conv);

			auto *f32_res = impl.allocate(spv::OpFConvert, builder.makeFloatType(32));
			f32_res->add_id(conv->id);
			impl.add(f32_res);

			auto *final_bitcast = impl.allocate(spv::OpBitcast, impl.ags.backdoor_instructions[0]);
			final_bitcast->add_id(f32_res->id);
			impl.add(final_bitcast);
		}
		break;
	}

	default:
		return false;
	}

	return true;
}

static spv::Id get_matmul_result_type(Converter::Impl &impl, uint32_t opcode)
{
	auto &builder = impl.builder();
	spv::Id rows_cols = builder.makeUintConstant(16);
	spv::Id use = builder.makeUintConstant(spv::CooperativeMatrixUseMatrixAccumulatorKHR);
	spv::Id scalar_type;

	switch (opcode)
	{
	case AmdExtD3DShaderIntrinsicsWaveMatrixOpcode_WMMA_F32_16X16X16_FP8_FP8:
	case AmdExtD3DShaderIntrinsicsWaveMatrixOpcode_WMMA_F32_16X16X16_F16:
		scalar_type = builder.makeFloatType(32);
		break;

	case AmdExtD3DShaderIntrinsicsWaveMatrixOpcode_WMMA_F16_16X16X16_F16:
		scalar_type = builder.makeFloatType(16);
		break;

	case AmdExtD3DShaderIntrinsicsWaveMatrixOpcode_WMMA_I32_16X16X16_I8:
		scalar_type = builder.makeIntType(32);
		break;

	default:
		return 0;
	}

	return builder.makeCooperativeMatrixType(scalar_type, rows_cols, rows_cols, use);
}

static uint32_t wmma_type_immediate(uint32_t fmt, uint32_t use)
{
	return (fmt << AmdExtD3DShaderIntrinsicsWaveMatrixModifier_DataFormatFlagShift) |
	       (use << AmdExtD3DShaderIntrinsicsWaveMatrixModifier_MatrixTypeFlagShift) |
	       (AmdExtD3DShaderIntrinsicsWaveMatrixShape_16X16 << AmdExtD3DShaderIntrinsicsWaveMatrixModifier_ShapeShift);
}

static bool get_matmul_operand_formats(uint32_t opcode, uint32_t *ab_fmt, uint32_t *c_fmt)
{
	switch (opcode)
	{
	case AmdExtD3DShaderIntrinsicsWaveMatrixOpcode_WMMA_F32_16X16X16_FP8_FP8:
		*ab_fmt = AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8;
		*c_fmt = AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F32;
		return true;
	case AmdExtD3DShaderIntrinsicsWaveMatrixOpcode_WMMA_F32_16X16X16_F16:
		*ab_fmt = AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16;
		*c_fmt = AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F32;
		return true;
	case AmdExtD3DShaderIntrinsicsWaveMatrixOpcode_WMMA_F16_16X16X16_F16:
		*ab_fmt = AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16;
		*c_fmt = AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16;
		return true;
	case AmdExtD3DShaderIntrinsicsWaveMatrixOpcode_WMMA_I32_16X16X16_I8:
		*ab_fmt = AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_I8;
		*c_fmt = AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_I32;
		return true;
	default:
		return false;
	}
}

// A 16x16 matrix in a wave32 holds 8 elements per invocation. In the register form the AGS channel passes,
// they are packed little-endian into dwords: one F32 or I32, two F16 or four FP8 or I8 elements per dword.
static constexpr uint32_t RawFragmentElements = 8;

static uint32_t raw_fragment_elements_per_dword(uint32_t fmt)
{
	switch (fmt)
	{
	case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F32:
	case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_I32:
		return 1;
	case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16:
		return 2;
	case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8:
	case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_I8:
		return 4;
	default:
		return 0;
	}
}

static spv::Id raw_fragment_scalar_type(Converter::Impl &impl, uint32_t fmt)
{
	auto &builder = impl.builder();
	switch (fmt)
	{
	case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F32:
		return builder.makeFloatType(32);
	case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16:
		return builder.makeFloatType(16);
	case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_I32:
		return builder.makeIntType(32);
	case AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_I8:
		return builder.makeIntType(8);
	default:
		return make_fp8_type(impl, false);
	}
}

static bool raw_fragment_is_integer(uint32_t fmt)
{
	return fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_I8 ||
	       fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_I32;
}

// build_coopmat_type only knows the formats the tracked path loads and stores. The integer ones are used by raw
// fragments only: they carry signed components (the multiply-add sets the signed operands).
static spv::Id build_raw_coopmat_type(Converter::Impl &impl, uint32_t type_imm)
{
	uint32_t fmt = get_type_data_format(type_imm);
	if (!raw_fragment_is_integer(fmt))
		return build_coopmat_type(impl, type_imm, false);

	auto &builder = impl.builder();
	auto use = convert_matrix_use(get_matrix_type(type_imm));
	if (get_matrix_shape(type_imm) != AmdExtD3DShaderIntrinsicsWaveMatrixShape_16X16 ||
	    use == spv::CooperativeMatrixUseMax)
		return 0;
	if ((fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_I32) !=
	    (use == spv::CooperativeMatrixUseMatrixAccumulatorKHR))
		return 0;

	spv::Id rows_cols = builder.makeUintConstant(16);
	return builder.makeCooperativeMatrixType(raw_fragment_scalar_type(impl, fmt), rows_cols, rows_cols,
	                                         builder.makeUintConstant(use));
}

static bool validate_raw_fragment_registers(Converter::Impl &impl, uint32_t base,
                                            AmdExtD3DShaderIntrinsicsWaveMatrixRegType reg_type)
{
	for (uint32_t i = 0; i < 4; i++)
	{
		const auto &inst = impl.ags.instructions[base + i];
		if (inst.phase != 0)
			return false;
		if ((inst.immediate >> AmdExtD3DShaderIntrinsicsWaveMatrixModifier_MatrixTileShift) != 0)
			return false;
		if (get_matrix_io_type(inst.immediate) != uint32_t(reg_type) ||
		    get_matrix_io_channel(inst.immediate) != i % 2 || get_matrix_io_register(inst.immediate) != i / 2)
			return false;
	}
	return true;
}

// Builds the coopmat of one operand from the 8 dwords of its 4 phase-0 instructions.
static spv::Id build_raw_fragment(Converter::Impl &impl, uint32_t base, uint32_t type_imm)
{
	auto &builder = impl.builder();
	uint32_t fmt = get_type_data_format(type_imm);
	uint32_t per_dword = raw_fragment_elements_per_dword(fmt);
	spv::Id coop_type = build_raw_coopmat_type(impl, type_imm);
	if (!per_dword || !coop_type)
		return 0;
	if (fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8 && !impl.options.wmma_fp8)
		return 0;

	spv::Id scalar_type = raw_fragment_scalar_type(impl, fmt);
	spv::Id zero = fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F32 ? builder.makeFloatConstant(0.0f) :
	                                                                          builder.makeNullConstant(scalar_type);
	auto *fill = impl.allocate(spv::OpCompositeConstruct, coop_type);
	fill->add_id(zero);
	impl.add(fill);
	spv::Id id = fill->id;

	for (uint32_t d = 0; d < RawFragmentElements / per_dword; d++)
	{
		const llvm::Value *dword = impl.ags.backdoor_instructions[base + d / 2]->getOperand(5 + d % 2);
		spv::Id dword_id = impl.get_id_for_value(dword);
		spv::Id lanes_id = dword_id;

		if (per_dword > 1)
		{
			spv::Id lane_type =
			    fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8 ? builder.makeUintType(8) : scalar_type;
			auto *cast = impl.allocate(spv::OpBitcast, builder.makeVectorType(lane_type, per_dword));
			cast->add_id(dword_id);
			impl.add(cast);
			lanes_id = cast->id;
		}

		for (uint32_t e = 0; e < per_dword; e++)
		{
			spv::Id elem_id;
			if (per_dword == 1)
			{
				auto *cast = impl.allocate(spv::OpBitcast, scalar_type);
				cast->add_id(lanes_id);
				impl.add(cast);
				elem_id = cast->id;
			}
			else
			{
				auto *ext = impl.allocate(
				    spv::OpCompositeExtract,
				    fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8 ? builder.makeUintType(8) : scalar_type);
				ext->add_id(lanes_id);
				ext->add_literal(e);
				impl.add(ext);
				elem_id = ext->id;
				if (fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8)
				{
					auto *cast = impl.allocate(spv::OpBitcast, scalar_type);
					cast->add_id(elem_id);
					impl.add(cast);
					elem_id = cast->id;
				}
			}

			auto *insert = impl.allocate(spv::OpCompositeInsert, coop_type);
			insert->add_id(elem_id);
			insert->add_id(id);
			insert->add_literal(d * per_dword + e);
			impl.add(insert);
			id = insert->id;
		}
	}

	return id;
}

// Rewrites the 8 phase-2 results to the dwords of `coopmat` in the register form (unused dwords are 0).
static bool emit_raw_fragment_results(Converter::Impl &impl, spv::Id coopmat, uint32_t fmt)
{
	auto &builder = impl.builder();
	uint32_t per_dword = raw_fragment_elements_per_dword(fmt);
	if (!per_dword || !validate_wmma_io_registers(impl, impl.ags.num_instructions - 8,
	                                              AmdExtD3DShaderIntrinsicsWaveMatrixRegType_RetVal_Reg, 2, false))
		return false;

	spv::Id scalar_type = raw_fragment_scalar_type(impl, fmt);
	for (uint32_t d = 0; d < 8; d++)
	{
		auto *inst = impl.ags.backdoor_instructions[impl.ags.num_instructions - 8 + d];
		spv::Id dword_id;

		if (d >= RawFragmentElements / per_dword)
		{
			dword_id = builder.makeUintConstant(0);
		}
		else
		{
			spv::Id elems[4];
			for (uint32_t e = 0; e < per_dword; e++)
			{
				auto *ext = impl.allocate(spv::OpCompositeExtract, scalar_type);
				ext->add_id(coopmat);
				ext->add_literal(d * per_dword + e);
				impl.add(ext);
				elems[e] = ext->id;
			}

			spv::Id packed = per_dword == 1 ? elems[0] : impl.build_vector(scalar_type, elems, per_dword);
			auto *cast = impl.allocate(spv::OpBitcast, builder.makeUintType(32));
			cast->add_id(packed);
			impl.add(cast);
			dword_id = cast->id;
		}

		impl.rewrite_value(inst, dword_id);
	}

	return true;
}

static bool emit_wmma_muladd_raw(Converter::Impl &impl)
{
	if (!validate_raw_fragment_registers(impl, 0, AmdExtD3DShaderIntrinsicsWaveMatrixRegType_A_TempReg) ||
	    !validate_raw_fragment_registers(impl, 4, AmdExtD3DShaderIntrinsicsWaveMatrixRegType_B_TempReg) ||
	    !validate_raw_fragment_registers(impl, 8, AmdExtD3DShaderIntrinsicsWaveMatrixRegType_Accumulator_TempReg) ||
	    impl.ags.instructions[12].phase != 1)
		return false;

	auto opcode = (impl.ags.instructions[12].immediate >> AmdExtD3DShaderIntrinsicsWaveMatrixOpcode_OpsShift) &
	              AmdExtD3DShaderIntrinsicsWaveMatrixOpcode_OpsMask;
	uint32_t ab_fmt, c_fmt;
	spv::Id type = get_matmul_result_type(impl, opcode);
	if (!type || !get_matmul_operand_formats(opcode, &ab_fmt, &c_fmt))
		return false;

	spv::Id a = build_raw_fragment(impl, 0, wmma_type_immediate(ab_fmt, AmdExtD3DShaderIntrinsicsWaveMatrixType_A));
	spv::Id b = build_raw_fragment(impl, 4, wmma_type_immediate(ab_fmt, AmdExtD3DShaderIntrinsicsWaveMatrixType_B));
	spv::Id c =
	    build_raw_fragment(impl, 8, wmma_type_immediate(c_fmt, AmdExtD3DShaderIntrinsicsWaveMatrixType_Accumulator));
	if (!a || !b || !c)
		return false;

	auto *muladd = impl.allocate(spv::OpCooperativeMatrixMulAddKHR, type);
	muladd->add_id(a);
	muladd->add_id(b);
	muladd->add_id(c);
	if (raw_fragment_is_integer(ab_fmt))
	{
		muladd->add_literal(spv::CooperativeMatrixOperandsMatrixASignedComponentsKHRMask |
		                    spv::CooperativeMatrixOperandsMatrixBSignedComponentsKHRMask |
		                    spv::CooperativeMatrixOperandsMatrixCSignedComponentsKHRMask |
		                    spv::CooperativeMatrixOperandsMatrixResultSignedComponentsKHRMask);
	}
	impl.add(muladd);

	return emit_raw_fragment_results(impl, muladd->id, c_fmt);
}

static bool emit_wmma_muladd(Converter::Impl &impl)
{
	if (impl.ags.raw_fragments)
		return emit_wmma_muladd_raw(impl);

	if (!validate_wmma_io_registers(impl, 0, AmdExtD3DShaderIntrinsicsWaveMatrixRegType_A_TempReg, 0, true))
		return false;
	if (!validate_wmma_io_registers(impl, 4, AmdExtD3DShaderIntrinsicsWaveMatrixRegType_B_TempReg, 0, true))
		return false;
	if (!validate_wmma_io_registers(impl, 8, AmdExtD3DShaderIntrinsicsWaveMatrixRegType_Accumulator_TempReg, 0, true))
		return false;

	if (impl.ags.instructions[12].phase != 1)
		return false;

	auto opcode = (impl.ags.instructions[12].immediate >> AmdExtD3DShaderIntrinsicsWaveMatrixOpcode_OpsShift) &
	              AmdExtD3DShaderIntrinsicsWaveMatrixOpcode_OpsMask;

	spv::Id type = get_matmul_result_type(impl, opcode);
	if (!type)
		return false;

	auto *muladd = impl.allocate(spv::OpCooperativeMatrixMulAddKHR, type);

	spv::Id a = impl.get_id_for_value(impl.ags.backdoor_instructions[0]->getOperand(5));
	spv::Id b = impl.get_id_for_value(impl.ags.backdoor_instructions[4]->getOperand(5));
	spv::Id c = impl.get_id_for_value(impl.ags.backdoor_instructions[8]->getOperand(5));

	muladd->add_id(a);
	muladd->add_id(b);
	muladd->add_id(c);
	impl.add(muladd);

	if (!emit_wmma_return_values(impl, type, muladd->id, 2))
	{
		LOGE("Failed to emit WMMA return values.\n");
		return false;
	}

	return true;
}

static spv::Id emit_wmma_complex_convert(Converter::Impl &impl, spv::Id coopmat,
                                         uint32_t type_imm, uint32_t output_immediate,
                                         bool saturating)
{
	uint32_t input_fmt = get_type_data_format(type_imm);
	uint32_t output_fmt = get_type_data_format(output_immediate);

	if (impl.options.wmma_fp8 &&
	    output_fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8 &&
	    (input_fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16 ||
	     input_fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F32) &&
	    saturating)
	{
		// Works around broken RDNA4 HW behavior.
		// Even when saturating, +/- inf becomes NaN.
		// To allow RADV to emit optimal code we have to explicitly "emulate" this HW bug.
		// Only do this fixup if we have native FP8, otherwise the compiler will not understand it
		// and likely emit worse code.
		coopmat = emit_coopmat_broken_saturation_fixup(impl, coopmat, build_coopmat_type(impl, type_imm, false));
	}

	// If this is supported, we can do everything in one go.
	spv::Id res_id = emit_coopmat_transpose_with_convert(impl, coopmat, type_imm, output_immediate, saturating);
	if (res_id != 0)
		return res_id;

	uint32_t input_use = get_matrix_type(type_imm);
	uint32_t output_use = get_matrix_type(output_immediate);
	auto in_use = convert_matrix_use(input_use);
	auto out_use = convert_matrix_use(output_use);

	spv::Id output_type = build_coopmat_type(impl, output_immediate, false);

	constexpr uint32_t FormatMask =
		AmdExtD3DShaderIntrinsicsWaveMatrixModifier_DataFormatFlagMask <<
		AmdExtD3DShaderIntrinsicsWaveMatrixModifier_DataFormatFlagShift;

	constexpr uint32_t TypeMask =
		AmdExtD3DShaderIntrinsicsWaveMatrixModifier_MatrixTypeFlagMask <<
		AmdExtD3DShaderIntrinsicsWaveMatrixModifier_MatrixTypeFlagShift;

	// Transpose in input format, convert later.
	uint32_t output_type_input_use_imm = output_immediate;
	output_type_input_use_imm &= ~TypeMask;
	output_type_input_use_imm |= impl.ags.instructions[4].immediate & TypeMask;
	spv::Id output_type_input_use = build_coopmat_type(impl, output_type_input_use_imm, false);

	uint32_t output_type_input_fmt_imm = output_immediate;
	output_type_input_fmt_imm &= ~FormatMask;
	output_type_input_fmt_imm |= impl.ags.instructions[4].immediate & FormatMask;
	spv::Id output_type_input_fmt = build_coopmat_type(impl, output_type_input_fmt_imm, false);

	if (!output_type || (!output_type_input_use && !output_type_input_fmt))
		return 0;

	// Transpose early if the target format does not support the input use.
	if (in_use != out_use && !output_type_input_use)
	{
		coopmat = emit_coopmat_transpose(impl, coopmat, type_imm, output_type_input_fmt_imm);
		if (!coopmat)
			return 0;
		in_use = out_use;
		output_type_input_use = output_type;
	}

	auto effective_input_fmt = input_fmt;
	auto effective_output_fmt = output_fmt;
	if (!impl.options.wmma_fp8)
	{
		if (effective_input_fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8)
			effective_input_fmt = AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16;
		if (effective_output_fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8)
			effective_output_fmt = AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16;
	}

	if (effective_input_fmt != effective_output_fmt)
	{
		auto *conv = impl.allocate(spv::OpFConvert, output_type_input_use);
		conv->add_id(coopmat);
		impl.add(conv);
		coopmat = conv->id;

		if (impl.options.wmma_fp8 && saturating &&
		    output_fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8)
		{
			impl.builder().addDecoration(
				coopmat, spv::DecorationSaturatedToLargestFloat8NormalConversionEXT);
		}
	}

	if (output_fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8 && !impl.options.wmma_fp8)
		coopmat = emit_coopmat_saturate_fp8(impl, coopmat, output_type_input_use);

	if (in_use != out_use)
	{
		coopmat = emit_coopmat_transpose(impl, coopmat, output_type_input_use_imm, output_immediate);
		if (!coopmat)
			return 0;
	}

	return coopmat;
}

// Raw fragments convert element by element within the invocation (element i of the input dwords becomes element i
// of the output dwords), which is what the matrix-type changes do on RDNA4, where the accumulator and B layouts
// coincide. No coopmat is involved, so this works at any wave size.
static spv::Id convert_raw_element(Converter::Impl &impl, spv::Id value, uint32_t in_fmt, uint32_t out_fmt)
{
	if (in_fmt == out_fmt)
		return value;
	auto *conv = impl.allocate(spv::OpFConvert, raw_fragment_scalar_type(impl, out_fmt));
	conv->add_id(value);
	impl.add(conv);
	return conv->id;
}

static bool emit_wmma_convert_raw(Converter::Impl &impl)
{
	auto &builder = impl.builder();
	if (!validate_raw_fragment_registers(impl, 0, AmdExtD3DShaderIntrinsicsWaveMatrixRegType_RetVal_Reg) ||
	    impl.ags.instructions[4].phase != 1 ||
	    !validate_wmma_io_registers(impl, impl.ags.num_instructions - 8,
	                                AmdExtD3DShaderIntrinsicsWaveMatrixRegType_RetVal_Reg, 2, false))
		return false;

	uint32_t output_immediate = 0, saturating = 0;
	if (!get_constant_operand(impl.ags.backdoor_instructions[4], 5, &output_immediate) ||
	    !get_constant_operand(impl.ags.backdoor_instructions[4], 6, &saturating) || saturating)
		return false;

	uint32_t input_immediate = impl.ags.instructions[4].immediate;
	if (!validate_convert_compatibility(input_immediate, output_immediate))
		return false;

	uint32_t in_fmt = get_type_data_format(input_immediate);
	uint32_t out_fmt = get_type_data_format(output_immediate);
	uint32_t in_per_dword = raw_fragment_elements_per_dword(in_fmt);
	uint32_t out_per_dword = raw_fragment_elements_per_dword(out_fmt);
	if (!in_per_dword || !out_per_dword || raw_fragment_is_integer(in_fmt) || raw_fragment_is_integer(out_fmt))
		return false;
	if ((in_fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8 ||
	     out_fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8) &&
	    !impl.options.wmma_fp8)
		return false;

	spv::Id elements[RawFragmentElements];
	for (uint32_t d = 0; d < RawFragmentElements / in_per_dword; d++)
	{
		spv::Id dword_id = impl.get_id_for_value(impl.ags.backdoor_instructions[d / 2]->getOperand(5 + d % 2));
		spv::Id lane_type = in_fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8 ?
		                        builder.makeUintType(8) :
		                        raw_fragment_scalar_type(impl, in_fmt);
		spv::Id lanes_id = dword_id;
		if (in_per_dword > 1)
		{
			auto *cast = impl.allocate(spv::OpBitcast, builder.makeVectorType(lane_type, in_per_dword));
			cast->add_id(dword_id);
			impl.add(cast);
			lanes_id = cast->id;
		}

		for (uint32_t e = 0; e < in_per_dword; e++)
		{
			spv::Id elem_id = lanes_id;
			if (in_per_dword > 1)
			{
				auto *ext = impl.allocate(spv::OpCompositeExtract, lane_type);
				ext->add_id(lanes_id);
				ext->add_literal(e);
				impl.add(ext);
				elem_id = ext->id;
			}
			if (in_per_dword == 1 || in_fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8)
			{
				auto *cast = impl.allocate(spv::OpBitcast, raw_fragment_scalar_type(impl, in_fmt));
				cast->add_id(elem_id);
				impl.add(cast);
				elem_id = cast->id;
			}
			elements[d * in_per_dword + e] = convert_raw_element(impl, elem_id, in_fmt, out_fmt);
		}
	}

	spv::Id out_scalar = raw_fragment_scalar_type(impl, out_fmt);
	for (uint32_t d = 0; d < 8; d++)
	{
		auto *inst = impl.ags.backdoor_instructions[impl.ags.num_instructions - 8 + d];
		spv::Id dword_id;
		if (d >= RawFragmentElements / out_per_dword)
		{
			dword_id = builder.makeUintConstant(0);
		}
		else
		{
			spv::Id packed = out_per_dword == 1 ?
			                     elements[d] :
			                     impl.build_vector(out_scalar, elements + d * out_per_dword, out_per_dword);
			auto *cast = impl.allocate(spv::OpBitcast, builder.makeUintType(32));
			cast->add_id(packed);
			impl.add(cast);
			dword_id = cast->id;
		}
		impl.rewrite_value(inst, dword_id);
	}

	if (in_fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16 ||
	    out_fmt == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_F16)
		builder.addCapability(spv::CapabilityFloat16);
	return true;
}

static bool emit_wmma_convert(Converter::Impl &impl)
{
	if (impl.ags.raw_fragments)
		return emit_wmma_convert_raw(impl);

	if (!validate_wmma_io_registers(impl, 0, AmdExtD3DShaderIntrinsicsWaveMatrixRegType_RetVal_Reg, 0, true))
		return false;

	if (impl.ags.instructions[4].phase != 1)
		return false;

	uint32_t output_immediate = 0;
	if (!get_constant_operand(impl.ags.backdoor_instructions[4], 5, &output_immediate))
		return false;

	uint32_t saturating = 0;
	if (!get_constant_operand(impl.ags.backdoor_instructions[4], 6, &saturating))
		return false;

	if (!validate_convert_compatibility(impl.ags.instructions[4].immediate, output_immediate))
		return false;

	spv::Id output_type = build_coopmat_type(impl, output_immediate, false);

	spv::Id res_id;

	if (impl.ags.instructions[4].immediate == output_immediate)
	{
		res_id = impl.get_id_for_value(impl.ags.backdoor_instructions[0]->getOperand(5));
	}
	else
	{
		spv::Id coopmat = impl.get_id_for_value(impl.ags.backdoor_instructions[0]->getOperand(5));
		res_id = emit_wmma_complex_convert(impl, coopmat, impl.ags.instructions[4].immediate,
		                                   output_immediate, saturating != 0);
		if (!res_id)
			return false;
	}

	if (!emit_wmma_return_values(impl, output_type, res_id, 2))
	{
		LOGE("Failed to emit WMMA return values.\n");
		return false;
	}

	return true;
}

struct WMMAAccessChain
{
	spv::Id chain_id;
	spv::Id stride_id;
	uint32_t alignment;
};

static WMMAAccessChain build_wmma_access_chain(
	Converter::Impl &impl, const llvm::Value *offset, const llvm::Value *stride)
{
	WMMAAccessChain ret = {};
	auto &builder = impl.builder();

	if (impl.ags.active_uav_op == DXIL::Op::AtomicBinOp)
	{
		// LDS access chains are in terms of u32 elements for whatever reason ...
		// This is convenient for us however, since SPIR-V is defined the same way.
		// TODO: Unsure what happens if the LDS pointer is u16, but FSR4 doesn't use that, so whatever.
		auto *chain = impl.allocate(spv::OpAccessChain,
		                            builder.makePointer(spv::StorageClassWorkgroup, builder.makeUintType(32)));
		chain->add_id(impl.ags.active_uav_ptr);
		chain->add_id(impl.get_id_for_value(offset));

		impl.add(chain);
		ret.chain_id = chain->id;
		ret.stride_id = impl.get_id_for_value(stride);
		return ret;
	}

	// Build the actual load.
	const auto &meta = impl.handle_to_resource_meta[impl.ags.active_uav_ptr];

	if (meta.storage == spv::StorageClassStorageBuffer || impl.ags.active_uav_op == DXIL::Op::AtomicBinOp)
	{
		spv::Id buffer_id = get_buffer_alias_handle(
			impl, meta, impl.ags.active_uav_ptr, RawType::Integer, RawWidth::B8, 1);

		if (!buffer_id)
		{
			LOGE("Failed to get buffer alias.\n");
			return ret;
		}

		// Cooperative matrix is in terms of elements of the value type, not bytes.
		// We could use 8-bit storage, but that means adding a lot of extra cruft ...
		auto *chain = impl.allocate(spv::OpAccessChain,
		                            builder.makePointer(spv::StorageClassStorageBuffer, builder.makeUintType(8)));
		chain->add_id(buffer_id);
		chain->add_id(builder.makeUintConstant(0));
		chain->add_id(impl.get_id_for_value(offset));

		impl.add(chain);
		ret.chain_id = chain->id;
		ret.stride_id = impl.get_id_for_value(stride);
	}
	else if (meta.storage == spv::StorageClassPhysicalStorageBuffer)
	{
		if (!impl.ags.u8_array_bda_type)
		{
			impl.ags.u8_array_bda_type = builder.makeRuntimeArray(builder.makeUintType(8));
			builder.addDecoration(impl.ags.u8_array_bda_type, spv::DecorationArrayStride, 1);
		}

		auto *cast = impl.allocate(spv::OpBitcast,
		                           builder.makePointer(spv::StorageClassPhysicalStorageBuffer, impl.ags.u8_array_bda_type));

		cast->add_id(impl.ags.active_uav_ptr);
		impl.add(cast);

		auto *chain = impl.allocate(spv::OpAccessChain,
		                            builder.makePointer(spv::StorageClassPhysicalStorageBuffer, builder.makeUintType(8)));
		chain->add_id(cast->id);
		chain->add_id(impl.get_id_for_value(offset));
		impl.add(chain);

		ret.chain_id = chain->id;
		ret.stride_id = impl.get_id_for_value(stride);
		ret.alignment = 16; // Unsure what requirements are here. Just do the simple thing.
	}
	else
	{
		LOGE("Expected BDA or SSBO for WMMA load-store.\n");
	}

	return ret;
}

static bool emit_wmma_store(Converter::Impl &impl)
{
	auto &builder = impl.builder();

	// Sanity check that we're reading from the hooked read opcode.
	if (impl.ags.backdoor_instructions[5]->getOperand(5) != impl.ags.active_read_backdoor)
		return false;

	if (impl.ags.instructions[0].phase != 0)
		return false;
	if (impl.ags.instructions[5].phase != 2)
		return false;

	if (!validate_wmma_io_registers(impl, 1, AmdExtD3DShaderIntrinsicsWaveMatrixRegType_RetVal_Reg, 1, true))
		return false;

	uint32_t type_immediate = impl.ags.instructions[5].immediate;
	bool column_major = ((type_immediate >> AmdExtD3DShaderIntrinsicsWaveMatrixModifier_LayoutFlagShift) &
	                     AmdExtD3DShaderIntrinsicsWaveMatrixModifier_LayoutFlagMask) != 0;

	auto chain = build_wmma_access_chain(impl, impl.ags.backdoor_instructions[0]->getOperand(5),
	                                     impl.ags.backdoor_instructions[0]->getOperand(6));

	if (chain.chain_id == 0)
		return false;

	spv::Id store_id = impl.get_id_for_value(impl.ags.backdoor_instructions[1]->getOperand(5));

	if (!impl.options.wmma_fp8 &&
	    get_type_data_format(type_immediate) == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8)
	{
		auto spv_use = convert_matrix_use(get_matrix_type(type_immediate));
		// Until we have proper FP8 support, we'll need to downconvert on store.
		store_id = emit_fp16_to_fp8_coopmat(impl, store_id, spv_use);
	}

	auto *store = impl.allocate(spv::OpCooperativeMatrixStoreKHR);
	store->add_id(chain.chain_id);
	store->add_id(store_id);
	store->add_id(builder.makeUintConstant(
		column_major ? spv::CooperativeMatrixLayoutColumnMajorKHR : spv::CooperativeMatrixLayoutRowMajorKHR));
	store->add_id(chain.stride_id);

	bool non_private = impl.execution_mode_meta.memory_model == spv::MemoryModelVulkan;

	if (chain.alignment)
	{
		store->add_literal(spv::MemoryAccessAlignedMask);
		store->add_literal(chain.alignment);
	}

	add_vkmm_access_qualifiers(impl, store, { non_private });

	impl.add(store);

	return true;
}

static void emit_subgroup_barrier(Converter::Impl &impl)
{
	auto &builder = impl.builder();
	auto *barrier = impl.allocate(spv::OpControlBarrier);
	barrier->add_id(builder.makeUintConstant(spv::ScopeSubgroup));
	barrier->add_id(builder.makeUintConstant(spv::ScopeSubgroup));
	barrier->add_id(builder.getWorkgroupBarrierSemanticsId());
	impl.add(barrier);
}

static bool emit_wmma_load(Converter::Impl &impl)
{
	auto &builder = impl.builder();

	// Sanity check that we're reading from the hooked read opcode.
	if (impl.ags.backdoor_instructions[1]->getOperand(5) != impl.ags.active_read_backdoor)
		return false;

	if (impl.ags.instructions[0].phase != 0)
		return false;
	if (impl.ags.instructions[1].phase != 1)
		return false;

	uint32_t type_immediate = impl.ags.instructions[1].immediate;
	spv::Id type_id = build_coopmat_type(impl, type_immediate, true);

	if (!type_id)
	{
		LOGE("Failed to create coopmat type.\n");
		return false;
	}

	auto chain = build_wmma_access_chain(impl, impl.ags.backdoor_instructions[0]->getOperand(5),
	                                     impl.ags.backdoor_instructions[0]->getOperand(6));

	if (chain.chain_id == 0)
		return false;

	bool column_major = ((type_immediate >> AmdExtD3DShaderIntrinsicsWaveMatrixModifier_LayoutFlagShift) &
	                     AmdExtD3DShaderIntrinsicsWaveMatrixModifier_LayoutFlagMask) != 0;

	// Workaround AGS omitting barriers.
	if (impl.ags.active_uav_op == DXIL::Op::AtomicBinOp)
		emit_subgroup_barrier(impl);

	auto *load = impl.allocate(spv::OpCooperativeMatrixLoadKHR, type_id);
	load->add_id(chain.chain_id);
	load->add_id(builder.makeUintConstant(
		column_major ? spv::CooperativeMatrixLayoutColumnMajorKHR : spv::CooperativeMatrixLayoutRowMajorKHR));
	load->add_id(chain.stride_id);

	bool non_private = impl.execution_mode_meta.memory_model == spv::MemoryModelVulkan;

	if (chain.alignment)
	{
		load->add_literal(spv::MemoryAccessAlignedMask);
		load->add_literal(chain.alignment);
	}

	add_vkmm_access_qualifiers(impl, load, { non_private });

	impl.add(load);

	// Workaround AGS omitting barriers.
	if (impl.ags.active_uav_op == DXIL::Op::AtomicBinOp)
		emit_subgroup_barrier(impl);

	spv::Id id = load->id;

	if (!impl.options.wmma_fp8 &&
	    get_type_data_format(type_immediate) == AmdExtD3DShaderIntrinsicsWaveMatrixDataFormat_FP8)
	{
		auto spv_use = convert_matrix_use(get_matrix_type(type_immediate));
		// Until we have proper FP8 support, we'll need to upconvert.
		id = emit_fp8_to_fp16_coopmat(impl, id, spv_use);
	}

	type_id = build_coopmat_type(impl, type_immediate, false);

	if (!emit_wmma_return_values(impl, type_id, id, 2))
	{
		LOGE("Failed to emit WMMA return values.\n");
		return false;
	}

	return true;
}

bool wmma_store_is_masked(Converter::Impl &impl, const llvm::StoreInst *inst)
{
	auto itr = impl.ags.coopmat_component_mapping.find(inst->getOperand(0));
	if (itr == impl.ags.coopmat_component_mapping.end() || itr->second.component == 0)
		return false;

	itr = impl.ags.coopmat_component_mapping.find(inst->getOperand(1));
	if (itr == impl.ags.coopmat_component_mapping.end() || itr->second.component == 0)
		return false;

	return true;
}

static spv::Id rewrite_gep_rdna3(Converter::Impl &impl, const llvm::Value *value, spv::Id id)
{
	if (impl.ags.column_oriented_allocas_or_globals.count(value) == 0)
		return id;

	auto &builder = impl.builder();
	auto *shift = impl.allocate(spv::OpShiftLeftLogical, builder.makeUintType(32));
	shift->add_id(id);
	shift->add_id(builder.makeUintConstant(1));
	impl.add(shift);

	auto *mask = impl.allocate(spv::OpBitwiseAnd, builder.makeUintType(32));
	mask->add_id(shift->id);
	mask->add_id(builder.makeUintConstant(7));
	impl.add(mask);

	spv::Id local_id_var = impl.spirv_module.get_builtin_shader_input(spv::BuiltInSubgroupLocalInvocationId);
	auto *load = impl.allocate(spv::OpLoad, builder.makeUintType(32));
	load->add_id(local_id_var);
	impl.add(load);

	auto *shift_down = impl.allocate(spv::OpShiftRightLogical, builder.makeUintType(32));
	shift_down->add_id(load->id);
	shift_down->add_id(builder.makeUintConstant(4));
	impl.add(shift_down);

	auto *add = impl.allocate(spv::OpIAdd, builder.makeUintType(32));
	add->add_id(mask->id);
	add->add_id(shift_down->id);
	impl.add(add);

	return add->id;
}

static const llvm::Value *get_underlying_gep_array(const llvm::GetElementPtrInst *gep)
{
	if (!gep)
		return nullptr;

	auto *source_variable = gep->getOperand(0);
	if (const auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(source_variable))
		return alloca;
	else if (const auto *global = llvm::dyn_cast<llvm::GlobalVariable>(source_variable))
		return global;
	return nullptr;
}

static const llvm::Value *get_underlying_gep_array(const llvm::ConstantExpr *cexpr)
{
	if (!cexpr)
		return nullptr;

	if (cexpr->getOpcode() != llvm::Instruction::GetElementPtr)
		return nullptr;

	// Not possible to constexpr-gep into alloca, since alloca isn't constant expression.
	auto *source_variable = cexpr->getOperand(0);
	if (const auto *global = llvm::dyn_cast<llvm::GlobalVariable>(source_variable))
		return global;
	return nullptr;
}

spv::Id rewrite_alloca_gep_index(Converter::Impl &impl, const llvm::GetElementPtrInst *gep, spv::Id id)
{
	auto *value = get_underlying_gep_array(gep);
	if (!value)
		return id;

	if (!llvm::isa<llvm::Constant>(gep->getOperand(2)))
	{
		spv::Id rdna3_gep_id = rewrite_gep_rdna3(impl, value, id);
		if (rdna3_gep_id != id)
			return rdna3_gep_id;
	}

	auto itr = impl.ags.alloca_or_global_tracking.find(value);
	if (itr == impl.ags.alloca_or_global_tracking.end())
		return id;

	if (itr->second.override_element_type && itr->second.override_element_stride)
	{
		auto split = split_index_scale_bias(gep->getOperand(2));
		if (!split.stride)
			return 0;
		if (split.stride != UINT32_MAX && split.stride != itr->second.override_element_stride)
			return 0;

		uint32_t const_index = 0;

		if (split.stride == UINT32_MAX && itr->second.override_element_stride && !split.index)
		{
			const_index = split.elem / itr->second.override_element_stride;
			split.elem -= const_index * itr->second.override_element_stride;
		}

		impl.ags.coopmat_component_mapping[gep] =
		    { itr->second.override_element_type, split.elem };

		// If we're writing anything other than the first element, skip the actual write.
		if (split.elem != 0)
			return UINT32_MAX;

		if (split.index)
			id = impl.get_id_for_value(split.index);
		else
			id = impl.builder().makeUintConstant(const_index);
	}

	return id;
}

static bool is_gep_instruction(const llvm::Value *value)
{
	if (llvm::isa<llvm::GetElementPtrInst>(value))
		return true;
	else if (const auto *cexpr = llvm::dyn_cast<llvm::ConstantExpr>(value))
		return cexpr->getOpcode() == llvm::Instruction::GetElementPtr;
	else
		return false;
}

bool analyze_ags_wmma_store(Converter::Impl &impl, const llvm::StoreInst *store)
{
	auto itr = impl.ags.coopmat_component_mapping.find(store->getOperand(0));
	if (itr == impl.ags.coopmat_component_mapping.end())
		return true;

	auto *store_ptr = store->getOperand(1);

	if (!is_gep_instruction(store_ptr))
	{
		LOGE("Trying to store a WMMA matrix without GEP.\n");
		return false;
	}

	auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(store_ptr);
	auto *cexpr = llvm::dyn_cast<llvm::ConstantExpr>(store_ptr);
	const llvm::Value *value = nullptr;
	if (gep)
		value = get_underlying_gep_array(gep);
	else if (cexpr)
		value = get_underlying_gep_array(cexpr);

	if (!value || (gep ? gep->getNumOperands() : cexpr->getNumOperands()) < 3)
	{
		LOGE("Trying to store WMMA to something not Alloca or global array.\n");
		return false;
	}

	const auto *index = gep ? gep->getOperand(2) : cexpr->getOperand(2);
	auto split = split_index_scale_bias(index);
	if (!split.stride)
		return false;

	auto &tracking = impl.ags.alloca_or_global_tracking[value];
	if (tracking.override_element_stride &&
	    tracking.override_element_stride != split.stride &&
	    split.stride != UINT32_MAX)
	{
		LOGE("Mismatch WMMA stride.\n");
		return false;
	}

	if (tracking.override_element_type && tracking.override_element_type != itr->second.type_id)
	{
		LOGE("Mismatch WMMA type.\n");
		return false;
	}

	if (split.stride == UINT32_MAX)
	{
		// Somewhat hacky, but this is the AGS assumption.
		tracking.override_element_stride = 8;

#if 0
		// This breaks in some cases.
		if (split.elem > itr->second.component)
		{
			if (tracking.override_element_stride == 0)
			{
				// We can deduce stride from this.
				tracking.override_element_stride = split.elem - itr->second.component;
			}
			else
			{
				// This isn't perfect if there are gaps in the writes, but we can assume that's not the case.
				tracking.override_element_stride =
					std::min<uint32_t>(split.elem - itr->second.component,
									   tracking.override_element_stride);
			}
		}
#endif
	}

	if (split.stride == UINT32_MAX && tracking.override_element_stride)
	{
		split.stride = tracking.override_element_stride;
		split.elem %= split.stride;
	}

	// If we have constant indices we don't know how the mapping works yet.
	if (split.elem != itr->second.component)
	{
		LOGE("Unexpected component mapping in WMMA store.\n");
		return false;
	}

	if (split.stride != UINT32_MAX)
		tracking.override_element_stride = split.stride;
	tracking.override_element_type = itr->second.type_id;
	return true;
}

static void analyze_dubious_implementation_defined_column_behavior(
	Converter::Impl &impl, const llvm::Value *value)
{
	// Try to figure out if the inserted element depends on manually adding elements from alloca().
	// This has different results on RDNA4 and RDNA3 and we can detect
	// this very specific case and rewrite the GEP to hack around it.

	if (!GlobalConfiguration::get().wmma_rdna3_workaround)
		return;

	if (const auto *binop = llvm::dyn_cast<llvm::BinaryOperator>(value))
	{
		analyze_dubious_implementation_defined_column_behavior(impl, binop->getOperand(0));
		analyze_dubious_implementation_defined_column_behavior(impl, binop->getOperand(1));
	}
	else if (const auto *cast = llvm::dyn_cast<llvm::CastInst>(value))
	{
		analyze_dubious_implementation_defined_column_behavior(impl, cast->getOperand(0));
	}
	else if (const auto *load = llvm::dyn_cast<llvm::LoadInst>(value))
	{
		auto *ptr = load->getPointerOperand();
		if (const auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(ptr))
		{
			if (const auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(gep->getOperand(0)))
			{
				auto *type = alloca->getType()->getPointerElementType();
				if (type->getTypeID() == llvm::Type::TypeID::ArrayTyID && type->getArrayNumElements() == 8)
				{
					impl.ags.column_oriented_allocas_or_globals.insert(alloca);
				}
			}
		}
	}
}

bool analyze_magic_ags_instruction(Converter::Impl &impl)
{
	if (impl.ags.num_instructions == 0)
		return true;

	// Raw fragments are plain dwords: nothing to track through phis, allocas and stores.
	if (impl.ags.raw_fragments)
		return true;

	bool has_wmma_return_values = false;
	spv::Id type_id = 0;
	uint32_t phase = 0;

	switch (impl.ags.instructions[0].opcode)
	{
	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixUavLoad:
	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixLdsLoad:
		has_wmma_return_values = impl.ags.num_instructions == 10;
		if (has_wmma_return_values)
		{
			type_id = build_coopmat_type(impl, impl.ags.instructions[1].immediate, false);
			phase = 2;
		}
		break;

	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixCopy:
		if (impl.ags.current_phase == 1)
		{
			if (impl.ags.num_instructions > 5)
			{
				// Apparently some shaders encode dummy inputs? Shift away useless stuff either way.
				memmove(impl.ags.instructions, impl.ags.instructions + (impl.ags.num_instructions - 5),
				        5 * sizeof(impl.ags.instructions[0]));
				memmove(impl.ags.backdoor_instructions, impl.ags.backdoor_instructions + (impl.ags.num_instructions - 5),
				        5 * sizeof(impl.ags.backdoor_instructions[0]));
				impl.ags.num_instructions = 5;
			}
		}
		has_wmma_return_values = impl.ags.num_instructions == 13;
		if (has_wmma_return_values)
		{
			uint32_t output_immediate = 0;
			if (!get_constant_operand(impl.ags.backdoor_instructions[4], 5, &output_immediate))
				return false;
			type_id = build_coopmat_type(impl, output_immediate, false);
			phase = 2;
		}
		break;

	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixMulAcc:
		has_wmma_return_values = impl.ags.num_instructions == 21;
		if (has_wmma_return_values)
		{
			auto opcode = (impl.ags.instructions[12].immediate >> AmdExtD3DShaderIntrinsicsWaveMatrixOpcode_OpsShift) &
			              AmdExtD3DShaderIntrinsicsWaveMatrixOpcode_OpsMask;
			type_id = get_matmul_result_type(impl, opcode);
			phase = 2;
		}
		break;

	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixFill:
		has_wmma_return_values = impl.ags.num_instructions == 9;
		if (has_wmma_return_values)
		{
			type_id = build_coopmat_type(impl, impl.ags.instructions[0].immediate, false);
			phase = 1;
		}
		break;

	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixElementFill:
		 has_wmma_return_values = impl.ags.num_instructions == 13;
		 if (has_wmma_return_values)
		 {
			 type_id = build_coopmat_type(impl, impl.ags.instructions[4].immediate, false);
			 // FSR4 workaround for RDNA3.
			 analyze_dubious_implementation_defined_column_behavior(
			     impl, impl.ags.backdoor_instructions[4]->getOperand(6));
			 phase = 2;
		 }
		 break;

	default:
		break;
	}

	if (has_wmma_return_values)
		return emit_wmma_return_values(impl, type_id, 0, phase);
	else
		return true;
}

bool emit_magic_ags_instruction(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	auto &builder = impl.builder();
	push_ags_instruction(impl, instruction);

	// We might be able to retire an instruction now.
	// Only support exactly what we need to support. Anything else will fail compilation.
	if (impl.ags.num_instructions == 0)
		return true;

	switch (impl.ags.instructions[0].opcode)
	{
	case AmdExtD3DShaderIntrinsicsOpcode_Readfirstlane:
	{
		// Don't bother with all the weird special cases.
		auto *op = impl.allocate(spv::OpGroupNonUniformBroadcastFirst, instruction);
		op->add_id(builder.makeUintConstant(spv::ScopeSubgroup));
		op->add_id(impl.get_id_for_value(instruction->getOperand(5)));

		impl.add(op);
		builder.addCapability(spv::CapabilityGroupNonUniformBallot);
		impl.ags.num_instructions = 0;
		break;
	}

	case AmdExtD3DShaderIntrinsicsOpcode_Readlane:
	{
		auto *op = impl.allocate(spv::OpGroupNonUniformBroadcast, instruction);
		op->add_id(builder.makeUintConstant(spv::ScopeSubgroup));
		op->add_id(impl.get_id_for_value(instruction->getOperand(5)));
		op->add_id(builder.makeUintConstant(impl.ags.instructions[0].immediate));

		impl.add(op);
		builder.addCapability(spv::CapabilityGroupNonUniformBallot);
		impl.ags.num_instructions = 0;
		break;
	}

	case AmdExtD3DShaderIntrinsicsOpcode_FloatConversion:
	{
		// F32 -> F16 bits in the low half; the shader's float controls make the conversion round to nearest even.
		if (impl.ags.instructions[0].immediate != AmdExtD3DShaderIntrinsicsFloatConversionOp_FToF16Near)
			return false;

		auto *value = impl.allocate(spv::OpBitcast, builder.makeFloatType(32));
		value->add_id(impl.get_id_for_value(instruction->getOperand(5)));
		impl.add(value);

		auto *half = impl.allocate(spv::OpFConvert, builder.makeFloatType(16));
		half->add_id(value->id);
		impl.add(half);

		auto *bits = impl.allocate(spv::OpBitcast, builder.makeUintType(16));
		bits->add_id(half->id);
		impl.add(bits);

		auto *op = impl.allocate(spv::OpUConvert, instruction);
		op->add_id(bits->id);
		impl.add(op);

		builder.addCapability(spv::CapabilityFloat16);
		builder.addCapability(spv::CapabilityInt16);
		impl.ags.num_instructions = 0;
		break;
	}

	case AmdExtD3DShaderIntrinsicsOpcode_LaneId:
	{
		spv::Id var_id = impl.spirv_module.get_builtin_shader_input(spv::BuiltInSubgroupLocalInvocationId);
		auto *load_op = impl.allocate(spv::OpLoad, instruction);
		load_op->add_id(var_id);
		impl.add(load_op);
		builder.addCapability(spv::CapabilityGroupNonUniform);
		impl.ags.num_instructions = 0;
		break;
	}

	case AmdExtD3DShaderIntrinsicsOpcode_DrawIndex:
	{
		spv::Id draw_index_id = impl.spirv_module.get_builtin_shader_input(spv::BuiltInDrawIndex);
		builder.addCapability(spv::CapabilityDrawParameters);

		auto *op = impl.allocate(spv::OpLoad, instruction);
		op->add_id(draw_index_id);
		impl.add(op);
		impl.ags.num_instructions = 0;
		break;
	}

	case AmdExtD3DShaderIntrinsicsOpcode_AtomicU64:
	{
		spv::Op atomic_op = spv::OpNop;
		if (impl.ags.num_instructions == 3)
		{
			switch (impl.ags.instructions[0].immediate)
			{
			case AmdExtD3DShaderIntrinsicsAtomicOp_MaxU64:
				atomic_op = spv::OpAtomicUMax;
				break;
			case AmdExtD3DShaderIntrinsicsAtomicOp_MinU64:
				atomic_op = spv::OpAtomicUMin;
				break;
			case AmdExtD3DShaderIntrinsicsAtomicOp_AddU64:
				atomic_op = spv::OpAtomicIAdd;
				break;
			case AmdExtD3DShaderIntrinsicsAtomicOp_XorU64:
				atomic_op = spv::OpAtomicXor;
				break;
			case AmdExtD3DShaderIntrinsicsAtomicOp_OrU64:
				atomic_op = spv::OpAtomicOr;
				break;
			case AmdExtD3DShaderIntrinsicsAtomicOp_AndU64:
				atomic_op = spv::OpAtomicAnd;
				break;
			case AmdExtD3DShaderIntrinsicsAtomicOp_XchgU64:
				atomic_op = spv::OpAtomicExchange;
				break;
			default:
				// CmpXchg isn't hard to support, just need to modify the impl a bit, but only care if we have to.
				LOGE("Unsupported AGS AtomicU64 variant: immediate %u.\n", impl.ags.instructions[0].immediate);
				return false;
			}

			bool ret = false;

			// Magic 64-bit image atomics.
			if ((impl.ags.active_uav_op == DXIL::Op::TextureStore ||
			     impl.ags.active_uav_op == DXIL::Op::BufferStore) && impl.ags.active_uav_ptr)
			{
				ret = emit_magic_ags_atomic_u64(impl, impl.ags.active_uav_ptr, atomic_op, instruction);
			}
			else
			{
				LOGE("Attempting to use AGS U64 atomic on unknown resource type.\n");
			}

			impl.ags.num_instructions = 0;
			return ret;
		}
		break;
	}

	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixUavLoad:
	{
		if (impl.ags.num_instructions == 10)
		{
			if (!emit_wmma_load(impl))
				return false;
			impl.ags.num_instructions = 0;
		}
		break;
	}

	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixUavStore:
	{
		if (impl.ags.num_instructions == 6)
		{
			if (!emit_wmma_store(impl))
				return false;
			impl.ags.num_instructions = 0;
		}
		break;
	}

	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixCopy:
	{
		if (impl.ags.current_phase == 1)
		{
			if (impl.ags.num_instructions > 5)
			{
				// Apparently some shaders encode dummy inputs? Shift away useless stuff either way.
				memmove(impl.ags.instructions, impl.ags.instructions + (impl.ags.num_instructions - 5),
				        5 * sizeof(impl.ags.instructions[0]));
				memmove(impl.ags.backdoor_instructions, impl.ags.backdoor_instructions + (impl.ags.num_instructions - 5),
				        5 * sizeof(impl.ags.backdoor_instructions[0]));
				impl.ags.num_instructions = 5;
			}
		}

		if (impl.ags.num_instructions == 13)
		{
			if (!emit_wmma_convert(impl))
				return false;
			impl.ags.num_instructions = 0;
		}
		break;
	}

	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixLdsLoad:
	{
		if (impl.ags.num_instructions == 10)
		{
			if (!emit_wmma_load(impl))
				return false;
			impl.ags.num_instructions = 0;
		}
		break;
	}

	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixLdsStore:
	{
		if (impl.ags.num_instructions == 6)
		{
			if (!emit_wmma_store(impl))
				return false;
			impl.ags.num_instructions = 0;
		}
		break;
	}

	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixMulAcc:
	{
		if (impl.ags.num_instructions == 21)
		{
			if (!emit_wmma_muladd(impl))
				return false;
			impl.ags.num_instructions = 0;
		}
		break;
	}

	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixFill:
	{
		if (impl.ags.num_instructions == 9)
		{
			if (!emit_wmma_fill(impl))
				return false;
			impl.ags.num_instructions = 0;
		}
		break;
	}

	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixElementFill:
	{
		if (impl.ags.num_instructions == 13)
		{
			if (!emit_wmma_element_insert(impl))
				return false;
			impl.ags.num_instructions = 0;
		}
		break;
	}

	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixLength:
	{
		if (!emit_wmma_length(impl))
			return false;
		impl.ags.num_instructions = 0;
		break;
	}

	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixElementExtract:
	{
		if (impl.ags.num_instructions == 5)
		{
			if (!emit_wmma_element_extract(impl))
				return false;
			impl.ags.num_instructions = 0;
		}
		break;
	}

	case AmdExtD3DShaderIntrinsicsOpcode_MatrixElementWiseArithmetic:
	{
		if (impl.ags.num_instructions == 17)
		{
			if (!emit_wmma_element_wise_arith(impl))
				return false;
			impl.ags.num_instructions = 0;
		}
		break;
	}

	case AmdExtD3DShaderIntrinsicsOpcode_Float8Conversion:
	{
		if (impl.ags.num_instructions == 1)
		{
			if (!emit_float8_conversion(impl))
				return false;
			impl.ags.num_instructions = 0;
		}
		break;
	}

	default:
		LOGE("Unsupported AGS magic instruction 0x%x (immediate %u).\n",
		     impl.ags.instructions[0].opcode,
		     impl.ags.instructions[0].immediate);
		return false;
	}

	return true;
}

static bool is_tracked_wmma_operand(const llvm::Value *value)
{
	return llvm::isa<llvm::Constant>(value) || llvm::isa<llvm::PHINode>(value) || llvm::isa<llvm::LoadInst>(value) ||
	       value_is_dx_op_instrinsic(value, DXIL::Op::AtomicCompareExchange);
}

void analyze_ags_raw_fragments(Converter::Impl &impl, const llvm::BasicBlock *bb)
{
	// Phase-0 calls of the sequence being collected. The inputs of a sequence are the last 12 (MulAcc) or 4 (Copy)
	// of them before its phase-1 call: a Copy can be preceded by dummy calls with constant data, which
	// analyze_magic_ags_instruction shifts away.
	Vector<const llvm::CallInst *> phase0;
	uint32_t sequence_opcode = 0;

	for (auto &inst : *bb)
	{
		auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
		uint32_t code = 0;
		if (!call || !value_is_dx_op_instrinsic(call, DXIL::Op::AtomicCompareExchange) ||
		    !get_constant_operand(call, 2, &code) || !is_ags_magic(code))
			continue;

		auto ags_inst = decode_ags_instruction(code);
		if (ags_inst.opcode != AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixMulAcc &&
		    ags_inst.opcode != AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixCopy)
		{
			phase0.clear();
			continue;
		}

		if (ags_inst.opcode != sequence_opcode)
			phase0.clear();
		sequence_opcode = ags_inst.opcode;

		if (ags_inst.phase == 0)
		{
			phase0.push_back(call);
			if (!is_tracked_wmma_operand(call->getOperand(5)) || !is_tracked_wmma_operand(call->getOperand(6)))
				impl.ags.raw_fragments = true;
		}
		else if (ags_inst.phase == 1)
		{
			// Tracked matrices are never constants, so a shader that passes real data as constants is raw too.
			size_t inputs = ags_inst.opcode == AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixMulAcc ? 12 : 4;
			for (size_t i = phase0.size() > inputs ? phase0.size() - inputs : 0; i < phase0.size(); i++)
			{
				if (llvm::isa<llvm::Constant>(phase0[i]->getOperand(5)) ||
				    llvm::isa<llvm::Constant>(phase0[i]->getOperand(6)))
					impl.ags.raw_fragments = true;
			}
			phase0.clear();
		}
	}
}

void push_ags_instruction(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	uint32_t op = 0;
	if (!get_constant_operand(instruction, 2, &op))
		return;

	if (!is_ags_magic(op))
		return;

	auto inst = decode_ags_instruction(op);

	switch (inst.opcode)
	{
	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixUavLoad:
	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixUavStore:
	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixCopy:
	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixLdsLoad:
	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixLdsStore:
	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixMulAcc:
	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixFill:
	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixElementFill:
	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixLength:
	case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixElementExtract:
	case AmdExtD3DShaderIntrinsicsOpcode_MatrixElementWiseArithmetic:
		if (impl.ags.raw_fragments && inst.opcode == AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixCopy)
			break;
		impl.shader_analysis.require_subgroups = true;
		impl.shader_analysis.require_wmma = true;
		break;
	}

	auto &ags = impl.ags;

	// Reset if we're beginning a new instruction sequence.
	// New instruction type, reset.
	if (inst.phase < ags.current_phase ||
	    (ags.num_instructions && inst.opcode != ags.instructions[0].opcode))
	{
		ags.reset();
	}

	if ((inst.phase == ags.current_phase || (inst.phase == ags.current_phase + 1)) &&
	    inst.phase <= ags.num_instructions &&
	    ags.num_instructions < AgsInstruction::MaxInstructions)
	{
		ags.instructions[ags.num_instructions] = inst;
		ags.backdoor_instructions[ags.num_instructions] = instruction;
		ags.num_instructions++;
		ags.current_phase = inst.phase;
	}
}

// This is done early to keep track of which resources are supposed to be redirected to AGS
// when dealing with buffer stores, etc.
bool analyze_prepass_ags_dxil_atomic_op(Converter::Impl &impl, const llvm::CallInst *instruction, uint32_t resource_index)
{
	// Special magic.
	if (resource_index == impl.ags.uav_magic_resource_type_index &&
	    value_is_dx_op_instrinsic(instruction, DXIL::Op::AtomicCompareExchange))
	{
		push_ags_instruction(impl, instruction);
		return true;
	}

	return false;
}

// This is done later where we do a more complex analysis.
bool analyze_ags_dxil_cmpxchg_op(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	auto itr = impl.llvm_value_to_uav_resource_index_map.find(instruction->getOperand(1));
	if (itr != impl.llvm_value_to_uav_resource_index_map.end())
	{
		// Special magic.
		if (itr->second == impl.ags.uav_magic_resource_type_index &&
		    value_is_dx_op_instrinsic(instruction, DXIL::Op::AtomicCompareExchange))
		{
			push_ags_instruction(impl, instruction);
			if (!analyze_magic_ags_instruction(impl))
				return false;
		}
	}

	return true;
}

bool analyze_ags_buffer_load(Converter::Impl &impl, const llvm::CallInst *instruction, AccessTracking *tracking)
{
	if (impl.ags.num_instructions == 1)
	{
		if (instruction->getOperand(2) == impl.ags.backdoor_instructions[0])
		{
			switch (impl.ags.instructions[0].opcode)
			{
			case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixUavStore:
				tracking->has_written = true;
				break;

			case AmdExtD3DShaderIntrinsicsOpcode_WaveMatrixUavLoad:
				tracking->has_read = true;
				break;

			default:
				return true;
			}

			// Be byte oriented.
			tracking->add_accessed_vecsize(RawType::Integer, RawWidth::B8, 1);

			return true;
		}
	}

	return false;
}

void analyze_ags_buffer_store(Converter::Impl &impl, const llvm::CallInst *instruction,
                              AccessTracking *tracking, DXIL::Op opcode)
{
	// Detect 64-bit atomics.
	if (impl.ags.num_instructions == 2 && impl.ags.backdoor_instructions[0] == instruction->getOperand(2))
	{
		auto itr = impl.llvm_value_to_uav_resource_index_map.find(instruction->getOperand(1));
		tracking->has_atomic = true;
		tracking->has_read = true;
		if (itr != impl.llvm_value_to_uav_resource_index_map.end())
		{
			impl.ags.active_uav_index = itr->second;
			impl.ags.active_uav_op = opcode;
		}

		// Mark 64-bit usage.
		if (opcode != DXIL::Op::TextureStore && opcode != DXIL::Op::TextureStoreSample)
			tracking->add_accessed_vecsize(RawType::Integer, RawWidth::B64, 1);
		else
			tracking->has_atomic_64bit = true;
	}
}

bool emit_ags_buffer_load(Converter::Impl &impl, const llvm::CallInst *instruction, DXIL::Op opcode)
{
	if (impl.ags.num_instructions == 1)
	{
		if (instruction->getOperand(2) == impl.ags.backdoor_instructions[0])
		{
			impl.ags.active_uav_ptr = impl.get_id_for_value(instruction->getOperand(1));
			impl.ags.active_uav_op = opcode;
			impl.ags.active_read_backdoor = instruction;
			return true;
		}
	}

	return false;
}

bool emit_ags_buffer_store(Converter::Impl &impl, const llvm::CallInst *instruction, spv::Id id)
{
	// Deferred 64-bit atomic. Resolve in a later AGS atomic.
	if (impl.ags.num_instructions == 2 && impl.ags.backdoor_instructions[0] == instruction->getOperand(2))
	{
		impl.ags.active_uav_ptr = id;
		impl.ags.active_uav_op = DXIL::Op::BufferStore;
		return true;
	}

	return false;
}

bool emit_ags_texture_store(Converter::Impl &impl, const llvm::CallInst *instruction, spv::Id id, bool multi_sampled)
{
	if (impl.ags.num_instructions == 2 &&
	    impl.ags.backdoor_instructions[0] == instruction->getOperand(2) && !multi_sampled)
	{
		impl.ags.active_uav_ptr = id;
		impl.ags.active_uav_op = DXIL::Op::TextureStore;
		return true;
	}

	return false;
}

bool emit_ags_resource_uav_handle(Converter::Impl &impl, const llvm::CallInst *instruction, uint32_t resource_range)
{
	if (resource_range == impl.ags.uav_magic_resource_type_index)
	{
		// Resources tied to constant uints are considered "magic".
		if (impl.ags.magic_ptr_id == 0)
		{
			spv::Id dummy_value = impl.spirv_module.allocate_id();
			impl.ags.magic_ptr_id = dummy_value;
		}

		impl.rewrite_value(instruction, impl.ags.magic_ptr_id);
		return true;
	}

	return false;
}

bool ags_llvm_load_filter(Converter::Impl &impl, Operation *op, const llvm::LoadInst *instruction)
{
	// Only load if it's the first element.
	auto component_itr = impl.ags.coopmat_component_mapping.find(instruction->getPointerOperand());
	if (component_itr != impl.ags.coopmat_component_mapping.end())
	{
		op->type_id = component_itr->second.type_id;
		impl.ags.coopmat_component_mapping[instruction] = component_itr->second;
		if (component_itr->second.component != 0)
			return true;
	}

	return false;
}

bool emit_ags_extract_value(Converter::Impl &impl, const llvm::ExtractValueInst *instruction)
{
	if (instruction->getAggregateOperand() == impl.ags.active_read_backdoor)
	{
		impl.ags.active_read_backdoor = instruction;
		return true;
	}

	return false;
}

bool ags_alloca_or_global_filter(Converter::Impl &impl, const llvm::Value *value, spv::Id &pointee_type_id)
{
	auto ags_itr = impl.ags.alloca_or_global_tracking.find(value);

	if (ags_itr != impl.ags.alloca_or_global_tracking.end() && ags_itr->second.override_element_type)
	{
		auto *element_type = value->getType()->getPointerElementType();
		uint32_t elems = element_type->getArrayNumElements();
		if (ags_itr->second.override_element_stride == 0)
		{
			LOGE("Element stride is currently unknown. Something must have been missed during analysis.\n");
			return false;
		}

		pointee_type_id = impl.builder().makeArrayType(
		    ags_itr->second.override_element_type,
		    impl.builder().makeUintConstant(elems / ags_itr->second.override_element_stride), 0);
	}

	return pointee_type_id != 0;
}

bool emit_ags_atomicrmw(Converter::Impl &impl, const llvm::AtomicRMWInst *instruction)
{
	if (instruction->getPointerOperand() == impl.ags.active_read_backdoor)
	{
		impl.ags.active_read_backdoor = instruction;
		return true;
	}

	return false;
}

bool emit_ags_getelementptr(Converter::Impl &impl, const llvm::GetElementPtrInst *instruction)
{
	if (impl.ags.num_instructions == 1)
	{
		if (instruction->getOperand(2) == impl.ags.backdoor_instructions[0] &&
		    DXIL::AddressSpace(instruction->getOperand(0)->getType()->getPointerAddressSpace()) ==
		    DXIL::AddressSpace::GroupShared)
		{
			impl.ags.active_uav_ptr = impl.get_id_for_value(instruction->getOperand(0));
			// Dummy, signal LDS operation.
			impl.ags.active_uav_op = DXIL::Op::AtomicBinOp;
			impl.ags.active_read_backdoor = instruction;
			return true;
		}
	}

	return false;
}

void ags_getelementptr_filter(Converter::Impl &impl, const llvm::GetElementPtrInst *instruction, spv::Id &type_id)
{
	if (const auto *value = get_underlying_gep_array(instruction))
	{
		auto override_itr = impl.ags.alloca_or_global_tracking.find(value);
		if (override_itr != impl.ags.alloca_or_global_tracking.end() && override_itr->second.override_element_type)
			type_id = override_itr->second.override_element_type;
	}
}

static spv::Id ags_build_cexpr_gep(Converter::Impl &impl, const llvm::Value *load_store_pointer, spv::Id &type_id,
                                   uint32_t &split_elem)
{
	if (auto *value = get_underlying_gep_array(llvm::dyn_cast<llvm::ConstantExpr>(load_store_pointer)))
	{
		auto itr = impl.ags.alloca_or_global_tracking.find(value);
		if (itr != impl.ags.alloca_or_global_tracking.end() && itr->second.override_element_type)
		{
			auto &builder = impl.builder();

			type_id = itr->second.override_element_type;
			auto *cexpr = llvm::cast<llvm::ConstantExpr>(load_store_pointer);

			auto split = split_index_scale_bias(cexpr->getOperand(2));
			if (!split.stride)
				return 0;
			if (split.stride != UINT32_MAX && split.stride != itr->second.override_element_stride)
				return 0;

			uint32_t const_index = 0;

			if (split.stride == UINT32_MAX && itr->second.override_element_stride && !split.index)
			{
				const_index = split.elem / itr->second.override_element_stride;
				split.elem -= const_index * itr->second.override_element_stride;
			}

			split_elem = split.elem;

			// If we're writing anything other than the first element, skip the actual write.
			if (split.elem != 0)
				return UINT32_MAX;

			spv::Id index_id = 0;

			if (split.index)
				index_id = impl.get_id_for_value(split.index);
			else
				index_id = impl.builder().makeUintConstant(const_index);

			auto *chain = impl.allocate(spv::OpAccessChain, builder.makePointer(spv::StorageClassPrivate, type_id));
			chain->add_id(impl.get_id_for_value(cexpr->getOperand(0)));
			chain->add_id(index_id);
			impl.add(chain);
			return chain->id;
		}
	}

	return 0;
}

bool ags_llvm_load_filter_cexpr(Converter::Impl &impl, const llvm::LoadInst *instruction)
{
	if (!impl.shader_analysis.require_wmma || impl.ags.raw_fragments)
		return false;

	uint32_t split_elem = 0;
	spv::Id type_id = 0;
	spv::Id ptr_id = ags_build_cexpr_gep(impl, instruction->getPointerOperand(), type_id, split_elem);

	if (ptr_id != 0)
		impl.ags.coopmat_component_mapping[instruction] = { type_id, split_elem };

	if (ptr_id != 0 && ptr_id != UINT32_MAX)
	{
		auto *load = impl.allocate(spv::OpLoad, instruction, type_id);
		load->add_id(ptr_id);
		impl.add(load);
	}

	return ptr_id != 0;
}

bool ags_store_filter(Converter::Impl &impl, const llvm::StoreInst *instruction)
{
	if (!impl.shader_analysis.require_wmma || impl.ags.raw_fragments)
		return false;

	uint32_t split_elem = 0;
	spv::Id type_id = 0;
	spv::Id ptr_id = ags_build_cexpr_gep(impl, instruction->getOperand(1), type_id, split_elem);

	if (ptr_id != 0 && ptr_id != UINT32_MAX)
	{
		auto *store = impl.allocate(spv::OpStore);
		store->add_id(ptr_id);
		store->add_id(impl.get_id_for_value(instruction->getOperand(0)));
		impl.add(store);
	}

	return ptr_id != 0;
}

bool ags_filter_phi(Converter::Impl &impl, const llvm::PHINode &instruction, spv::Id &override_type)
{
	for (uint32_t i = 0; i < instruction.getNumIncomingValues() && override_type == 0; i++)
	{
		auto *incoming = instruction.getIncomingValue(i);
		auto itr = impl.ags.coopmat_component_mapping.find(incoming);
		if (itr != impl.ags.coopmat_component_mapping.end())
		{
			override_type = itr->second.type_id;
			impl.ags.coopmat_component_mapping[&instruction] = { override_type, itr->second.component };
			if (itr->second.component != 0)
			{
				// Dummy value, will not actually emit a PHI. Just need to forward the mapping.
				return true;
			}
		}
	}

	return false;
}
}
