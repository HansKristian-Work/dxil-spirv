/* Copyright (c) 2019-2022 Hans-Kristian Arntzen for Valve Corporation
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

#include "dxil_buffer.hpp"
#include "dxil_common.hpp"
#include "dxil_sampling.hpp"
#include "dxil_ags.hpp"
#include "dxil_resources.hpp"
#include "logging.hpp"
#include "opcodes/converter_impl.hpp"
#include "spirv_module.hpp"

namespace dxil_spv
{
static bool type_needs_storage_16bit_cast(Converter::Impl &impl, const llvm::Type *element_type)
{
	// SM 6.0 shenanigans. The store operations are tagged as 16-bit,
	// but that's bogus, it's actually 32-bit and we have to upcast.
	// min16int is always implemented as 16-bit since games rely on it.
	return !impl.execution_mode_meta.native_16bit_operations &&
		   (impl.options.min_precision_prefer_native_16bit ||
			element_type->getTypeID() == llvm::Type::TypeID::IntegerTyID) &&
		   type_is_16bit(element_type);
}

static RawWidth get_buffer_access_bits_per_component(
	Converter::Impl &impl, spv::StorageClass storage, const llvm::Type *element_type)
{
    if (impl.execution_mode_meta.native_16bit_operations &&
            (storage == spv::StorageClassPhysicalStorageBuffer || storage == spv::StorageClassStorageBuffer) &&
            type_is_16bit(element_type))
	{
		return RawWidth::B16;
	}
	else if (type_is_64bit(element_type))
		return RawWidth::B64;
	else
		return RawWidth::B32;
}

void emit_buffer_synchronization_validation(Converter::Impl &impl,
                                            const llvm::CallInst *instruction,
                                            BDAOperation bda_operation,
                                            bool is_vector)
{
	if (!impl.options.instruction_instrumentation.enabled ||
	    impl.options.instruction_instrumentation.type != InstructionInstrumentationType::BufferSynchronizationValidation)
	{
		return;
	}

	spv::Id image_id = impl.get_id_for_value(instruction->getOperand(1));
	const auto &meta = impl.handle_to_resource_meta[image_id];

	if (meta.storage != spv::StorageClassPhysicalStorageBuffer && meta.instrumentation.bda_id == 0)
		return;

	auto &builder = impl.builder();
	spv::Id stride_id = 0;
	spv::Id offset_id = 0;
	spv::Id elem_id = 0;
	spv::Id len_id = 0;

	if (bda_operation == BDAOperation::Store || bda_operation == BDAOperation::Load)
	{
		const bool is_load = bda_operation == BDAOperation::Load;
		const bool is_composite_type = is_load || is_vector;

		llvm::Type *value_type = is_load ? instruction->getType() : instruction->getOperand(4)->getType();

		const llvm::Type *element_type;
		if (is_composite_type)
			element_type = get_composite_element_type(value_type);
		else
			element_type = value_type;

		if (meta.kind == DXIL::ResourceKind::RawBuffer || meta.kind == DXIL::ResourceKind::StructuredBuffer)
		{
			unsigned num_elems = 0;

			if (is_vector)
			{
				num_elems = get_composite_element_count(value_type);
			}
			else
			{
				unsigned mask;
				if (bda_operation == BDAOperation::Load)
				{
					auto &access_meta = impl.llvm_composite_meta[instruction];
					mask = access_meta.access_mask & 0xf;
				}
				else
				{
					mask = llvm::cast<llvm::ConstantInt>(instruction->getOperand(8))->getUniqueInteger().getZExtValue();
				}

				for (unsigned i = 0; i < 4; i++)
					if ((mask & (1u << i)) != 0)
						num_elems = i + 1;
			}

			unsigned width = raw_width_to_bits(get_buffer_access_bits_per_component(impl, meta.storage, element_type));

			len_id = builder.makeUintConstant(num_elems * width / 8);
		}

		if (meta.kind == DXIL::ResourceKind::RawBuffer)
		{
			offset_id = impl.get_id_for_value(instruction->getOperand(2));
		}
		else if (meta.kind == DXIL::ResourceKind::StructuredBuffer)
		{
			elem_id = impl.get_id_for_value(instruction->getOperand(2));
			if (!llvm::isa<llvm::UndefValue>(instruction->getOperand(3)))
				offset_id = impl.get_id_for_value(instruction->getOperand(3));
			stride_id = builder.makeUintConstant(meta.stride);
		}
		else if (meta.kind == DXIL::ResourceKind::TypedBuffer)
		{
			elem_id = impl.get_id_for_value(instruction->getOperand(2));
			stride_id = meta.instrumentation.elem_size_id;
			len_id = meta.instrumentation.elem_size_id;
		}
		else
		{
			elem_id = impl.get_id_for_value(instruction->getOperand(2));
			stride_id = builder.makeUintConstant(16);
			len_id = stride_id;
		}
	}
	else
	{
		unsigned elem_index;

		if (value_is_dx_op_instrinsic(instruction, DXIL::Op::AtomicCompareExchange))
			elem_index = 2;
		else
			elem_index = 3;

		if (meta.kind == DXIL::ResourceKind::RawBuffer)
		{
			offset_id = impl.get_id_for_value(instruction->getOperand(elem_index));
		}
		else if (meta.kind == DXIL::ResourceKind::StructuredBuffer)
		{
			elem_id = impl.get_id_for_value(instruction->getOperand(elem_index));
			if (!llvm::isa<llvm::UndefValue>(instruction->getOperand(elem_index + 1)))
				offset_id = impl.get_id_for_value(instruction->getOperand(elem_index + 1));
			stride_id = builder.makeUintConstant(meta.stride);
		}
		else if (meta.kind == DXIL::ResourceKind::TypedBuffer)
		{
			elem_id = impl.get_id_for_value(instruction->getOperand(elem_index));
			stride_id = meta.instrumentation.elem_size_id;
		}

		len_id = builder.makeUintConstant(instruction->getType()->getIntegerBitWidth() / 8);
	}

	spv::Id total_offset_id = 0;

	if (elem_id != 0)
	{
		auto *mul = impl.allocate(spv::OpIMul, builder.makeUintType(32));
		mul->add_id(elem_id);
		mul->add_id(stride_id);
		impl.add(mul);
		total_offset_id = mul->id;
	}

	if (!total_offset_id)
	{
		total_offset_id = offset_id;
	}
	else if (offset_id != 0)
	{
		auto *add = impl.allocate(spv::OpIAdd, builder.makeUintType(32));
		add->add_id(total_offset_id);
		add->add_id(offset_id);
		impl.add(add);
		total_offset_id = add->id;
	}

	spv::Id call_id = impl.spirv_module.get_helper_call_id(HelperCall::ValidateBDALoadStore);
	auto *call = impl.allocate(spv::OpFunctionCall, builder.makeBoolType());
	call->add_id(call_id);
	call->add_id(meta.instrumentation.bda_id ? meta.instrumentation.bda_id : impl.get_id_for_value(instruction->getOperand(1)));
	call->add_id(total_offset_id);
	call->add_id(len_id);
	call->add_id(builder.makeUintConstant(unsigned(bda_operation)));

	auto *load_invocation_id = impl.allocate(spv::OpLoad, builder.makeUintType(32));
	load_invocation_id->add_id(impl.instrumentation.invocation_id_var_id);
	impl.add(load_invocation_id);

	call->add_id(load_invocation_id->id);

	if (meta.instrumentation.resource_size_id)
	{
		auto *in_bounds = impl.allocate(spv::OpULessThan, builder.makeBoolType());

		if (meta.kind == DXIL::ResourceKind::TypedBuffer)
			in_bounds->add_id(elem_id);
		else
			in_bounds->add_id(total_offset_id);
		in_bounds->add_id(meta.instrumentation.resource_size_id);

		impl.add(in_bounds);
		call->add_id(in_bounds->id);
	}
	else
	{
		call->add_id(builder.makeBoolConstant(true));
	}

	impl.add(call);

	auto *expect_true = impl.allocate(spv::OpAssumeTrueKHR);
	expect_true->add_id(call->id);
	// Automatically synthesize the fault code based on sync counter.
	impl.add(expect_true);
}

bool raw_access_byte_address_can_vectorize(Converter::Impl &impl, const llvm::Type *type,
                                           const llvm::Value *byte_offset,
                                           unsigned vecsize)
{
	bool npot_vec_size = (vecsize & (vecsize - 1)) != 0;

	// vec3 vectorization requires scalar block layout always.
	// For byte address buffers, robustness must be checked per component, and a vectorized vec3 load
	// can straddle the boundary. If the hardware is known not to support per-component robustness correctly,
	// avoid vectorizing this case.
	if ((!impl.options.scalar_block_layout || !impl.options.supports_per_component_robustness) && npot_vec_size)
		return false;

	// Alignment for BAB is 16 byte, and it must support per-component robustness.
	// Even if we can vectorize, we need to handle that different 16 byte loads need separate loads.
	if (vecsize > 4 && !impl.options.supports_per_component_robustness)
		return false;

	if (impl.options.ssbo_alignment > 16 && npot_vec_size)
		return false;

	// If implementation doesn't do the wrapping implicitly we cannot do it ourselves
	// since we cannot express it as a simple mask.
	if (npot_vec_size && !impl.options.ssbo_wraps_32bit_before_robustness)
		return false;

	// The rules for raw BAB vectorization are pretty simple.
	// If the offset % element_size == 0, we can translate that load to a clean vectorized load-store.
	// vec3 is the special case due to robustness, but robustness2 will generally have 16 byte alignment here,
	// so it should be fine.
	unsigned addr_shift_log2 = raw_buffer_data_type_to_addr_shift_log2(impl, type);

	RawBufferAccessSplit split = {};
	// If we achieve a successful split, we can vectorize.
	return extract_raw_buffer_access_split(byte_offset, 1, addr_shift_log2, vecsize, split);
}

bool raw_access_structured_can_vectorize(
		Converter::Impl &impl, const llvm::Type *type,
		const llvm::Value *index, unsigned stride,
		const llvm::Value *byte_offset,
		unsigned vecsize)
{
	bool npot_vec_size = (vecsize & (vecsize - 1)) != 0;

	// npot vectorization requires scalar block layout always.
	if (!impl.options.scalar_block_layout && npot_vec_size)
		return false;

	unsigned addr_shift_log2 = raw_buffer_data_type_to_addr_shift_log2(impl, type);
	unsigned element_size = (1u << addr_shift_log2) * vecsize;
	unsigned alignment = element_size & -int(element_size);

	if (impl.options.conservative_ssbo_vectorization && !npot_vec_size)
	{
		// In this mode, the compiler assumes alignment based on the type being loaded, up to 16 byte.
		// Defeats any bad attempt to vectorize based on constant or scaled indices.
		// This only applies to drivers where we deliberately skirt the rules around alignment, i.e. NVIDIA.
		// However, NVIDIA normally uses the raw access chain path, so this path
		// is only relevant when running in RenderDoc for example.

		uint32_t compiler_implied_alignment = 1;
		for (uint32_t align = 16; align > 1; align /= 2)
		{
			if ((element_size & (align - 1)) == 0)
			{
				compiler_implied_alignment = align;
				break;
			}
		}

		// If the underlying descriptor has an alignment which does not match what compiler implies,
		// we cannot vectorize.
		if (stride % compiler_implied_alignment)
			return false;
	}

	// A hypothetical offset buffer must be able to cleanly divide by element_size.
	// If stride aligns properly, we know we will never need offset buffers.
	if ((stride & (impl.options.ssbo_alignment - 1)) != 0)
	{
		// Mostly relevant for vec3 here, where the binding alignment is smaller than element size divider.
		if (element_size > alignment)
			return false;
	}

	RawBufferAccessSplit split = {};
	return extract_raw_buffer_access_split(index, stride, addr_shift_log2, vecsize, split) &&
	       extract_raw_buffer_access_split(byte_offset, 1, addr_shift_log2, vecsize, split);
}

unsigned raw_access_byte_address_vectorize(
	Converter::Impl &impl, const llvm::Type *type,
    const llvm::Value *byte_offset, uint32_t vecsize)
{
	// TODO: It's theoretically possible to split massive loads into chunks of 2 or 4,
	// but that's overkill for now.
	// The current relevant implementation is NV where we have raw access chains anyway,
	// so this is kind of moot in practice, and AMD supports per component robustness natively.
	if (vecsize > AccessTracking::MaxVecSize || vecsize == 1)
		return 1;

	if (raw_access_byte_address_can_vectorize(impl, type, byte_offset, vecsize))
		return vecsize;
	else
		return 1;
}

unsigned raw_access_structured_vectorize(
	Converter::Impl &impl, const llvm::Type *type,
	const llvm::Value *index,
	unsigned stride,
    const llvm::Value *byte_offset,
	uint32_t vecsize)
{
	// TODO: It's theoretically possible to split massive load-store into chunks of 2 or 4,
	// but that's overkill for now.
	if (vecsize > AccessTracking::MaxVecSize || vecsize == 1)
		return 1;

	if (raw_access_structured_can_vectorize(impl, type, index, stride, byte_offset, vecsize))
		return vecsize;
	else
		return 1;
}

static spv::Id build_accumulate_offsets(Converter::Impl &impl, const spv::Id *ids, unsigned count)
{
	spv::Id accumulated_id = 0;
	for (unsigned i = 0; i < count; i++)
	{
		if (!ids[i])
			continue;

		if (!accumulated_id)
		{
			accumulated_id = ids[i];
		}
		else
		{
			auto *add_op = impl.allocate(spv::OpIAdd, impl.builder().makeUintType(32));
			add_op->add_id(accumulated_id);
			add_op->add_id(ids[i]);
			impl.add(add_op);
			accumulated_id = add_op->id;
		}
	}

	if (!accumulated_id)
		accumulated_id = impl.builder().makeUintConstant(0);

	return accumulated_id;
}

static spv::Id build_structured_index(Converter::Impl &impl, const llvm::Value *index,
                                      unsigned stride,
                                      const llvm::Value *byte_offset,
                                      unsigned addr_shift_log2,
                                      unsigned vecsize)
{
	auto &builder = impl.builder();
	RawBufferAccessSplit stride_split = {};
	RawBufferAccessSplit byte_split = {};

	if (impl.options.instruction_instrumentation.enabled &&
	    impl.options.instruction_instrumentation.type == InstructionInstrumentationType::ExpectAssume)
	{
		uint32_t max_unwrapped_index = UINT32_MAX / stride;
		// If this fails, application is likely doing something rather dodgy.
		// We expect clamping behavior in D3D12 API, but real world implementations have a tendency to wrap
		// around back to a 0 index.
		auto *check_invariance = impl.allocate(spv::OpULessThanEqual, builder.makeBoolType());
		check_invariance->add_id(impl.get_id_for_value(index));
		check_invariance->add_id(builder.makeUintConstant(max_unwrapped_index));
		impl.add(check_invariance);

		auto *assert_op = impl.allocate(spv::OpAssumeTrueKHR);
		assert_op->add_id(check_invariance->id);
		assert_op->add_id(impl.builder().makeUintConstant(ExpectAssumeQuestionableStructuredOverflow));
		impl.add(assert_op);
	}

	if (extract_raw_buffer_access_split(index, stride, addr_shift_log2, vecsize, stride_split) &&
	    extract_raw_buffer_access_split(byte_offset, 1, addr_shift_log2, vecsize, byte_split))
	{
		stride_split.bias += byte_split.bias;
		byte_split.bias = 0;

		spv::Id offsets_id[3] = {};

		if (stride_split.dynamic_index)
		{
			if (stride_split.scale != 1)
			{
				auto *scale_op = impl.allocate(spv::OpIMul, builder.makeUintType(32));
				scale_op->add_id(impl.get_id_for_value(stride_split.dynamic_index));
				scale_op->add_id(builder.makeUintConstant(stride_split.scale));
				impl.add(scale_op);
				offsets_id[0] = scale_op->id;
			}
			else
				offsets_id[0] = impl.get_id_for_value(stride_split.dynamic_index);
		}

		if (byte_split.dynamic_index)
		{
			if (byte_split.scale != 1)
			{
				auto *scale_op = impl.allocate(spv::OpIMul, builder.makeUintType(32));
				scale_op->add_id(builder.makeUintConstant(byte_split.scale));
				scale_op->add_id(impl.get_id_for_value(byte_split.dynamic_index));
				impl.add(scale_op);
				offsets_id[1] = scale_op->id;
			}
			else
				offsets_id[1] = impl.get_id_for_value(byte_split.dynamic_index);
		}

		if (stride_split.bias)
			offsets_id[2] = builder.makeUintConstant(stride_split.bias);

		// byte_split bias is folded.

		return build_accumulate_offsets(impl, offsets_id, 3);
	}
	else
	{
		assert(vecsize == 1);
		spv::Id offsets_id[2] = {};

		// Do it the conservative way.
		if (stride != (1u << addr_shift_log2))
		{
			auto *scale_op = impl.allocate(spv::OpIMul, builder.makeUintType(32));
			scale_op->add_id(impl.get_id_for_value(index));
			scale_op->add_id(builder.makeUintConstant(stride / (1u << addr_shift_log2)));
			impl.add(scale_op);
			offsets_id[0] = scale_op->id;
		}
		else
			offsets_id[0] = impl.get_id_for_value(index);

		offsets_id[1] = build_index_divider(impl, byte_offset, addr_shift_log2, 1, false);

		return build_accumulate_offsets(impl, offsets_id, 2);
	}
}

unsigned raw_buffer_data_type_to_addr_shift_log2(Converter::Impl &impl, const llvm::Type *data_type)
{
	assert(!llvm::isa<llvm::VectorType>(data_type));

	// A 16-bit raw load is only actually 16-bit if native 16-bit operations are enabled.
	if (impl.execution_mode_meta.native_16bit_operations && type_is_16bit(data_type))
		return 1;
	else if (type_is_64bit(data_type))
		return 3;
	else
		return 2;
}

static BufferAccessInfo build_buffer_access(Converter::Impl &impl, const llvm::CallInst *instruction,
                                            unsigned operand_offset,
                                            spv::Id index_offset_id,
                                            const llvm::Type *data_type,
                                            uint32_t vecsize, bool external_alignment_signal)
{
	auto &builder = impl.builder();
	spv::Id image_id = impl.get_id_for_value(instruction->getOperand(1));
	const auto &meta = impl.handle_to_resource_meta[image_id];

	spv::Id index_id = 0;
	unsigned raw_vecsize = 1;
	unsigned addr_shift_log2 = raw_buffer_data_type_to_addr_shift_log2(impl, data_type);

	// If we have conservative vectorization, we cannot infer higher alignment than reality.
	// Otherwise, implementation must assume that scalar base pointer is possible.
	bool block_vectorization = impl.options.conservative_ssbo_vectorization && meta.force_scalar_alignment &&
	                           !external_alignment_signal;

	if (meta.kind == DXIL::ResourceKind::RawBuffer)
	{
		if (!block_vectorization)
		{
			// For raw buffers, the index is in bytes.
			raw_vecsize = raw_access_byte_address_vectorize(impl, data_type, instruction->getOperand(2 + operand_offset), vecsize);
		}

		// If we emulate with texel buffers we will never observe the u32 wrapping, so insert that manually.
		// We are not required to implement the wrapping per component as our test coverage demonstrates,
		// so we can just do the wrap once here.
		bool requires_explicit_wrap =
				!impl.options.ssbo_wraps_32bit_before_robustness || meta.storage == spv::StorageClassUniformConstant ||
				(impl.options.instruction_instrumentation.enabled &&
				 impl.options.instruction_instrumentation.type == InstructionInstrumentationType::ExpectAssume);

		index_id = build_index_divider(impl, instruction->getOperand(2 + operand_offset),
		                               addr_shift_log2, raw_vecsize, requires_explicit_wrap);
	}
	else if (meta.kind == DXIL::ResourceKind::StructuredBuffer)
	{
		if (!block_vectorization)
		{
			raw_vecsize = raw_access_structured_vectorize(
				impl, data_type,
				instruction->getOperand(2 + operand_offset),
				meta.stride,
				instruction->getOperand(3 + operand_offset),
				vecsize);
		}

		index_id = build_structured_index(
			impl,
			instruction->getOperand(2 + operand_offset),
			meta.stride,
			instruction->getOperand(3 + operand_offset),
			addr_shift_log2,
			raw_vecsize);
	}
	else
		index_id = impl.get_id_for_value(instruction->getOperand(2 + operand_offset));

	if (index_offset_id)
	{
		// If we need offset buffers, we should never hit this case.
		assert((raw_vecsize & (raw_vecsize - 1)) == 0);
		unsigned vectorized_addr_shift_log2 = addr_shift_log2 + log2i_floor(raw_vecsize);

		// Need to shift the offset buffer last minute instead.
		if (meta.aliased)
		{
			spv::Id vec_type = builder.makeVectorType(builder.makeUintType(32), 2);
			Operation *shift_op = impl.allocate(spv::OpShiftRightLogical, vec_type);
			shift_op->add_id(index_offset_id);

			spv::Id shamt[2];
			shamt[0] = shamt[1] = builder.makeUintConstant(vectorized_addr_shift_log2);
			spv::Id const_vec = impl.build_constant_vector(builder.makeUintType(32), shamt, 2);

			shift_op->add_id(const_vec);
			impl.add(shift_op);

			index_offset_id = shift_op->id;
		}

		Operation *extract_offset = impl.allocate(spv::OpCompositeExtract, builder.makeUintType(32));
		extract_offset->add_id(index_offset_id);
		extract_offset->add_literal(0);
		impl.add(extract_offset);

		Operation *extract_len = impl.allocate(spv::OpCompositeExtract, builder.makeUintType(32));
		extract_len->add_id(index_offset_id);
		extract_len->add_literal(1);
		impl.add(extract_len);

		Operation *add_op = impl.allocate(spv::OpIAdd, builder.makeUintType(32));
		add_op->add_ids({ index_id, extract_offset->id });
		impl.add(add_op);

		Operation *compare_op = impl.allocate(spv::OpULessThan, builder.makeBoolType());
		compare_op->add_ids({ index_id, extract_len->id });
		impl.add(compare_op);

		// If we have an offset ID, it also means we cannot rely on accurate robustness.
		// To handle this, we will range check and fabricate an invalid index, which is guaranteed to trip OOB.
		// This avoids us having to inject branches.
		// Choose 0x3ffffffc since it is the largest index (for 32-bit) that won't overflow 4GB offset (will break some drivers),
		// and we potentially need to write 4 elements.
		// If the allocation in question was really 4GB, then we will never trigger OOB check anyways.
		// For typed buffers, there is no address computation in the shader, so we should be able to do UINT_MAX.

		Operation *select_op = impl.allocate(spv::OpSelect, builder.makeUintType(32));

		uint32_t oob_index;
		if (meta.kind == DXIL::ResourceKind::TypedBuffer)
		{
			oob_index = 0xffffffffu;
		}
		else if (raw_vecsize != 1)
		{
			oob_index = 0xffffffffu >> vectorized_addr_shift_log2;
		}
		else
		{
			// Safe region of 3 is to avoid changing older shaders.
			// We normally don't expect to expose offset buffer + long vector.
			uint32_t safe_region = std::max<uint32_t>(3u, vecsize - 1u);
			oob_index = (0xffffffffu >> addr_shift_log2) - safe_region;
		}

		select_op->add_ids({ compare_op->id, add_op->id, builder.makeUintConstant(oob_index) });
		impl.add(select_op);

		index_id = select_op->id;
	}

	return { index_id, raw_vecsize };
}

static spv::Id build_physical_pointer_address_for_raw_load_store(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	auto &builder = impl.builder();
	spv::Id ptr_id = impl.get_id_for_value(instruction->getOperand(1));
	const auto &meta = impl.handle_to_resource_meta[ptr_id];

	// A root descriptor flagged as a raw address: DXIL's two 32-bit operands are the low
	// and high halves of a 64-bit address relative to the descriptor's buffer device
	// address (root_va + (uint64_t(elementIndex) << 32) + elementOffset). Add the low half
	// with carry, then the high half to the high word.
	if (meta.raw_address)
	{
		spv::Id lo_id = impl.get_id_for_value(instruction->getOperand(2));
		spv::Id hi_id = impl.get_id_for_value(instruction->getOperand(3));
		spv::Id base_plus_lo = emit_u32x2_u32_add(impl, ptr_id, lo_id);

		spv::Id uint_type = builder.makeUintType(32);
		auto *lo_op = impl.allocate(spv::OpCompositeExtract, uint_type);
		lo_op->add_id(base_plus_lo);
		lo_op->add_literal(0);
		impl.add(lo_op);

		auto *high_op = impl.allocate(spv::OpCompositeExtract, uint_type);
		high_op->add_id(base_plus_lo);
		high_op->add_literal(1);
		impl.add(high_op);

		auto *add_high_op = impl.allocate(spv::OpIAdd, uint_type);
		add_high_op->add_ids({ high_op->id, hi_id });
		impl.add(add_high_op);

		spv::Id elems[2] = { lo_op->id, add_high_op->id };
		return impl.build_vector(uint_type, elems, 2);
	}

	spv::Id index_id = impl.get_id_for_value(instruction->getOperand(2));
	spv::Id element_offset = 0;
	if (meta.stride != 0)
		element_offset = impl.get_id_for_value(instruction->getOperand(3));

	spv::Id byte_offset_id = 0;
	if (meta.stride)
	{
		auto *stride_op = impl.allocate(spv::OpIMul, builder.makeUintType(32));
		stride_op->add_id(index_id);
		stride_op->add_id(builder.makeUintConstant(meta.stride));
		impl.add(stride_op);

		auto *offset_op = impl.allocate(spv::OpIAdd, builder.makeUintType(32));
		offset_op->add_id(stride_op->id);
		offset_op->add_id(element_offset);
		impl.add(offset_op);

		byte_offset_id = offset_op->id;
	}
	else
	{
		byte_offset_id = index_id;
	}

	return emit_u32x2_u32_add(impl, ptr_id, byte_offset_id);
}

static spv::Id build_vectorized_physical_load_store_access(Converter::Impl &impl, const llvm::CallInst *instruction,
                                                           unsigned vecsize, const llvm::Type *element_type)
{
	spv::Id ptr_id = impl.get_id_for_value(instruction->getOperand(1));
	const auto &meta = impl.handle_to_resource_meta[ptr_id];

	// A raw address root always goes through the raw pointer arithmetic path so the high
	// address half (elementIndex) is added; an access chain can only carry the low half.
	if (meta.raw_address)
		return 0;

	// If we can express this as a plain access chain, do so for clarity and ideally better perf.
	// If we cannot do it trivially, fallback to raw pointer arithmetic.
	bool can_vectorize = false;

	if (meta.stride)
	{
		if (raw_access_structured_can_vectorize(impl, element_type,
		                                        instruction->getOperand(2), meta.stride,
		                                        instruction->getOperand(3), vecsize))
		{
			can_vectorize = true;
		}
	}
	else if (raw_access_byte_address_can_vectorize(impl, element_type,
	                                               instruction->getOperand(2), vecsize))
	{
		can_vectorize = true;
	}

	if (can_vectorize)
	{
		auto access = build_buffer_access(impl, instruction, 0, 0, element_type, vecsize, true);
		return access.index_id;
	}
	else
		return 0;
}

static bool emit_physical_buffer_load_instruction(Converter::Impl &impl, const llvm::CallInst *instruction,
                                                  const Converter::Impl::ResourceMeta &meta,
                                                  uint32_t vecsize, uint32_t alignment = 0,
                                                  bool is_vector = false)
{
	auto &builder = impl.builder();

	uint32_t alignment_argument_index = is_vector ? 4 : 5;
	if (alignment == 0 && !get_constant_operand(instruction, alignment_argument_index, &alignment))
		return false;

	auto *element_type = get_composite_element_type(instruction->getType());
	// If we can express this as a plain access chain, do so for clarity and ideally better perf.
	// If we cannot do it trivially, fallback to raw pointer arithmetic.
	spv::Id array_id = build_vectorized_physical_load_store_access(impl, instruction, vecsize, element_type);

	spv::Id physical_type_id;
	spv::Op value_cast_op;
	get_physical_load_store_cast_info(impl, element_type, physical_type_id, value_cast_op);

	if (vecsize > 1)
		physical_type_id = builder.makeVectorType(physical_type_id, vecsize);

	auto scalar_alignment = get_type_scalar_alignment(impl, element_type);
	// Fixup broken DXIL.
	alignment = std::max<uint32_t>(alignment, scalar_alignment);

	auto tmp_ptr_meta = meta.physical_pointer_meta;
	tmp_ptr_meta.stride = array_id ? vecsize * scalar_alignment : 0;
	spv::Id ptr_type_id = impl.get_physical_pointer_block_type(physical_type_id, tmp_ptr_meta);

	if (tmp_ptr_meta.stride && (tmp_ptr_meta.stride & (tmp_ptr_meta.stride - 1)) == 0)
	{
		alignment = std::max<uint32_t>(alignment, tmp_ptr_meta.stride);
		alignment = std::min<uint32_t>(alignment, 16);
	}

	// Handle misaligned SRV/UAV root descriptors
	if (meta.force_scalar_alignment)
		alignment = scalar_alignment;

	spv::Id u64_ptr_id;
	if (array_id)
		u64_ptr_id = impl.get_id_for_value(instruction->getOperand(1));
	else
		u64_ptr_id = build_physical_pointer_address_for_raw_load_store(impl, instruction);

	emit_buffer_synchronization_validation(impl, instruction, BDAOperation::Load, is_vector);

	auto *ptr_bitcast_op = impl.allocate(spv::OpBitcast, ptr_type_id);
	ptr_bitcast_op->add_id(u64_ptr_id);
	impl.add(ptr_bitcast_op);

	auto *chain_op = impl.allocate(spv::OpInBoundsAccessChain,
								   builder.makePointer(spv::StorageClassPhysicalStorageBuffer, physical_type_id));
	chain_op->add_id(ptr_bitcast_op->id);
	chain_op->add_id(builder.makeUintConstant(0));
	if (array_id)
		chain_op->add_id(array_id);
	impl.add(chain_op);

	auto *load_op = impl.allocate(spv::OpLoad, physical_type_id);
	load_op->add_id(chain_op->id);
	load_op->add_literal(spv::MemoryAccessAlignedMask);
	load_op->add_literal(alignment);
	add_vkmm_access_qualifiers(impl, load_op, meta.vkmm);

	impl.add(load_op, meta.physical_pointer_meta.rov);

	spv::Id loaded_id = load_op->id;

	if (value_cast_op != spv::OpNop)
	{
		spv::Id type_id = impl.get_type_id(element_type);
		if (vecsize > 1)
			type_id = builder.makeVectorType(type_id, vecsize);
		auto *cast_op = impl.allocate(value_cast_op, type_id);
		cast_op->add_id(loaded_id);
		impl.add(cast_op);
		loaded_id = cast_op->id;
	}

	impl.rewrite_value(instruction, loaded_id);

	// Sparse feedback for root descriptors is always undefined.
	auto &access_meta = impl.llvm_composite_meta[instruction];
	if (is_vector)
		access_meta.access_mask_is_undef = 0x2;
	else
		access_meta.access_mask_is_undef = 0x10;

	if (vecsize == 1 || is_vector)
		access_meta.forced_composite = false;

	return true;
}

struct RawAccessChain
{
    spv::Id ptr_id;
    spv::Id component_type_id;
    spv::Id vector_type_id;
    unsigned alignment;
};

static bool buffer_access_is_raw_access_chain(Converter::Impl &impl, const Converter::Impl::ResourceMeta &meta)
{
    return impl.options.nv_raw_access_chains &&
            (meta.storage == spv::StorageClassStorageBuffer || meta.storage == spv::StorageClassPhysicalStorageBuffer);
}

static RawAccessChain emit_raw_access_chain(Converter::Impl &impl, const Converter::Impl::ResourceMeta &meta,
                                            const llvm::CallInst *inst, const llvm::Type *element_type, unsigned vecsize)
{
	auto &builder = impl.builder();
	spv::Id raw_component_type_id;
	RawAccessChain raw = {};

	// If we're storing to min16 types and we use native 16-bit in arithmetic,
	// we have to expand to 32-bit before storing :(
	// This will probably fall over with int vs uint, since we don't know how to sign-extend.
	if (type_needs_storage_16bit_cast(impl, element_type))
	{
		if (element_type->getTypeID() == llvm::Type::TypeID::HalfTyID)
			raw_component_type_id = builder.makeFloatType(32);
		else
			raw_component_type_id = builder.makeUintType(32);
	}
	else
		raw_component_type_id = impl.get_type_id(element_type);

	spv::Id vec_type = vecsize > 1 ? builder.makeVectorType(raw_component_type_id, vecsize) : raw_component_type_id;
	spv::Id ptr_vec_type = builder.makePointer(spv::StorageClassStorageBuffer, vec_type);

	builder.addCapability(spv::CapabilityRawAccessChainsNV);
	builder.addExtension("SPV_NV_raw_access_chains");

	auto *op = impl.allocate(spv::OpRawAccessChainNV, ptr_vec_type);
	op->add_id(impl.get_id_for_value(inst->getOperand(1)));

	unsigned scalar_size = builder.getScalarTypeWidth(raw_component_type_id) / 8;

	if (meta.kind == DXIL::ResourceKind::RawBuffer)
	{
		unsigned addr_shift_log2 = raw_buffer_data_type_to_addr_shift_log2(impl, element_type);

		// We can never infer more than 16 byte of alignment since the BAB descriptor is at most 16 bytes.
		if (raw_access_byte_address_can_vectorize(impl, element_type, inst->getOperand(2), 4))
			raw.alignment = 4;
		else if (raw_access_byte_address_can_vectorize(impl, element_type, inst->getOperand(2), 2))
			raw.alignment = 2;
		else
			raw.alignment = 1;

		if (raw.alignment != 1 && raw.alignment * scalar_size <= 16 && vecsize <= raw.alignment)
		{
			// If we can prove vectorization, we can treat this as a structured buffer instead.
			// That way we needlessly avoid per-component robustness.
			// BAB descriptor range is aligned to 16 bytes, so we cannot use PerElementMask if the load
			// can straddle a 16 byte boundary.
			// If we care enough, we can split this load into two, and use per-element on both, but that's overkill.

			bool requires_wrap = !impl.options.raw_access_chain_wraps_32bit_before_robustness ||
			                     (impl.options.instruction_instrumentation.enabled &&
			                      impl.options.instruction_instrumentation.type ==
			                      InstructionInstrumentationType::ExpectAssume);

			spv::Id element_id = build_index_divider(impl, inst->getOperand(2), addr_shift_log2, raw.alignment,
			                                         requires_wrap);

			op->add_id(builder.makeUintConstant(raw.alignment * scalar_size));
			op->add_id(element_id);
			op->add_id(builder.makeUintConstant(0));
			op->add_literal(spv::RawAccessChainOperandsRobustnessPerElementNVMask);
		}
		else
		{
			op->add_id(builder.makeUintConstant(0));
			op->add_id(builder.makeUintConstant(0));
			op->add_id(impl.get_id_for_value(inst->getOperand(2)));
			op->add_literal(spv::RawAccessChainOperandsRobustnessPerComponentNVMask);
		}
	}
	else
	{
		op->add_id(builder.makeUintConstant(meta.stride));
		op->add_id(impl.get_id_for_value(inst->getOperand(2)));
		op->add_id(impl.get_id_for_value(inst->getOperand(3)));
		op->add_literal(spv::RawAccessChainOperandsRobustnessPerElementNVMask);

		// We can never infer more than 16 byte alignment.
		// https://github.com/microsoft/DirectX-Specs/blob/master/d3d/D3D12RevisedCreateViews.md#runtime-validation
		// "For structured buffers:
		// Offset must be aligned to the highest divisible alignment of the following bytes [2,4,8,16].
		// This works out to be min(1 << ffs(stride),16)"

		// Need extra check for stride alignment since we can normally "vectorize" vec3 structured buffers
		// if SSBO alignment is 4. However, we also need to make sure the alignment is correct before accepting.

		raw.alignment = 1;

		for (unsigned align_vecsize = 8, max_scalar_size = 2; align_vecsize; align_vecsize /= 2, max_scalar_size *= 2)
		{
			if (scalar_size <= max_scalar_size &&
			    (meta.stride & (scalar_size * align_vecsize - 1)) == 0 &&
			    raw_access_structured_can_vectorize(
				    impl, element_type,
				    inst->getOperand(2), meta.stride, inst->getOperand(3), align_vecsize))
			{
				raw.alignment = align_vecsize;
				break;
			}
		}
	}

	if (meta.force_scalar_alignment)
		raw.alignment = 1;

	raw.alignment *= scalar_size;
	raw.component_type_id = raw_component_type_id;
	raw.vector_type_id = vec_type;
	raw.ptr_id = op->id;

	impl.add(op);

	if (meta.non_uniform)
		builder.addDecoration(op->id, spv::DecorationNonUniform);

	if (meta.physical_pointer_meta.nonwritable)
		builder.addDecoration(op->id, spv::DecorationNonWritable);
	if (meta.physical_pointer_meta.coherent && impl.execution_mode_meta.memory_model == spv::MemoryModelGLSL450)
		builder.addDecoration(op->id, spv::DecorationCoherent);

	return raw;
}

static bool emit_buffer_load_raw_chain_instruction(Converter::Impl &impl, const llvm::CallInst *instruction,
                                                   const Converter::Impl::ResourceMeta &meta,
                                                   Converter::Impl::CompositeMeta &access_meta,
                                                   const llvm::Type *target_type,
                                                   unsigned num_elements)
{
	auto raw = emit_raw_access_chain(impl, meta, instruction, target_type, num_elements);

	auto *load_op = impl.allocate(spv::OpLoad, instruction, raw.vector_type_id);
	load_op->add_id(raw.ptr_id);
	load_op->add_literal(spv::MemoryAccessAlignedMask);
	load_op->add_literal(raw.alignment);
	add_vkmm_access_qualifiers(impl, load_op, meta.vkmm);
	impl.add(load_op);

	if (type_needs_storage_16bit_cast(impl, target_type))
	{
		Operation *narrow_op;

		if (target_type->getTypeID() == llvm::Type::TypeID::HalfTyID)
		{
			narrow_op = impl.allocate(
				spv::OpFConvert,
				impl.get_type_id(DXIL::ComponentType::F16, 1, num_elements));
		}
		else
		{
			narrow_op = impl.allocate(
				spv::OpUConvert,
				impl.get_type_id(DXIL::ComponentType::U16, 1, num_elements));
		}

		narrow_op->add_id(load_op->id);
		impl.add(narrow_op);
		impl.rewrite_value(instruction, narrow_op->id);
	}

	access_meta.forced_composite = false;
	return true;
}

bool emit_buffer_load_instruction(Converter::Impl &impl, const llvm::CallInst *instruction, bool is_vector)
{
	if (emit_ags_buffer_load(impl, instruction, DXIL::Op::BufferLoad))
		return true;
	if (emit_nvapi_buffer_load(impl, instruction, DXIL::Op::BufferLoad))
		return true;

	// Elide dead loads.
	if (!impl.composite_is_accessed(instruction))
		return true;

	auto &builder = impl.builder();
	spv::Id image_id = impl.get_id_for_value(instruction->getOperand(1));
	spv::Id image_type_id = impl.get_type_id(image_id);
	const auto &meta = impl.handle_to_resource_meta[image_id];

	auto &access_meta = impl.llvm_composite_meta[instruction];
	auto access_mask = access_meta.access_mask;

	auto *result_type = instruction->getType();
	const auto *element_type = get_composite_element_type(result_type);

	bool sparse = false;
	unsigned vecsize;

	uint32_t smeared_access_mask = access_mask & 0xf;
	smeared_access_mask |= smeared_access_mask >> 1u;
	smeared_access_mask |= smeared_access_mask >> 2u;

	if (!smeared_access_mask)
		smeared_access_mask = 1;

	if (is_vector)
	{
		sparse = (access_mask & (1u << 1)) != 0;
		vecsize = get_composite_element_count(result_type);
	}
	else
	{
		sparse = (access_mask & (1u << 4)) != 0;
		vecsize = access_mask_to_vecsize(smeared_access_mask);
	}

	// We cannot vectorize these loads.
	if (meta.storage == spv::StorageClassUniformConstant)
		vecsize = 1;

	if (meta.storage == spv::StorageClassPhysicalStorageBuffer)
	{
		// We don't know more about alignment in SM 5.1 BufferStore.
		// We know the type must be 32-bit however ...
		// Might be possible to do some fancy analysis to deduce a better alignment.

		return emit_physical_buffer_load_instruction(impl, instruction, meta,
		                                             vecsize, 4, is_vector);
	}

	emit_buffer_synchronization_validation(impl, instruction, BDAOperation::Load, is_vector);

	bool raw_access_chain = buffer_access_is_raw_access_chain(impl, meta) && !sparse;
	if (raw_access_chain)
		return emit_buffer_load_raw_chain_instruction(impl, instruction, meta, access_meta, element_type, vecsize);

	bool is_typed = meta.kind == DXIL::ResourceKind::TypedBuffer;
	auto access = build_buffer_access(impl, instruction, 0, meta.index_offset_id,
	                                  element_type,
	                                  vecsize, false);

	auto width = get_buffer_access_bits_per_component(impl, meta.storage, element_type);
	RawType raw_type = element_type->getTypeID() == llvm::Type::TypeID::DoubleTyID ?
	                   RawType::Float : RawType::Integer;

	image_id = get_buffer_alias_handle(impl, meta, image_id, raw_type, width, access.raw_vec_size);
	bool vectorized_load = access.raw_vec_size != 1;

	// Sparse information is stored in the 5th component.
	if (sparse)
		builder.addCapability(spv::CapabilitySparseResidency);

	if (!is_typed)
	{
		// Unroll up to 4 loads. Ideally, we'd probably use physical_storage_buffer here, but unfortunately we have no indication
		// how many components we need to load here, and the number of components we load is not necessarily constant,
		// so we cannot reliably encode this information in the SRV.
		// The best we can do is to infer it from stride if we can.
		bool ssbo = meta.storage == spv::StorageClassStorageBuffer;
		unsigned conservative_num_elements;
		if (vectorized_load)
			conservative_num_elements = vecsize;
		else if (is_vector)
			conservative_num_elements = get_composite_element_count(result_type);
		else
			conservative_num_elements = access_mask_to_vecsize(smeared_access_mask);

		vecsize = access.raw_vec_size;

		// Intentionally leave uninitialized.
		spv::Id component_ids[DXIL::MaxLongVectorComponents];

		spv::Id extracted_id_type = raw_type == RawType::Integer ?
		                            builder.makeUintType(raw_width_to_bits(width)) :
		                            builder.makeFloatType(raw_width_to_bits(width));

		if (vectorized_load)
			extracted_id_type = builder.makeVectorType(extracted_id_type, vecsize);

		spv::Id constructed_id = 0;

		bool need_cast = (element_type->getTypeID() != llvm::Type::TypeID::IntegerTyID) ||
		                 type_needs_storage_16bit_cast(impl, element_type);

		// FP64 is handled directly.
		if (element_type->getTypeID() == llvm::Type::TypeID::DoubleTyID)
			need_cast = false;

		if (ssbo && sparse)
		{
			LOGW("Cannot use SSBOs and sparse feedback. >:( Fallback back to dummy code.\n");
			sparse = false;
			access_meta.access_mask_is_undef = is_vector ? 0x2 : 0x10;
		}

		if (ssbo)
		{
			spv::Id ptr_type = builder.makePointer(spv::StorageClassStorageBuffer, extracted_id_type);
			for (unsigned i = 0; i < (vectorized_load ? 1 : conservative_num_elements); i++)
			{
				if (vectorized_load || is_vector || (access_mask & (1u << i)) != 0)
				{
					auto *chain_op = impl.allocate(spv::OpAccessChain, ptr_type);
					chain_op->add_id(image_id);
					chain_op->add_id(builder.makeUintConstant(0));
					chain_op->add_id(impl.build_offset(access.index_id, i));
					impl.add(chain_op);

					if (meta.non_uniform)
						builder.addDecoration(chain_op->id, spv::DecorationNonUniform);

					auto *load_op = impl.allocate(spv::OpLoad, extracted_id_type);
					load_op->add_id(chain_op->id);

					add_vkmm_access_qualifiers(impl, load_op, meta.vkmm);
					impl.add(load_op, meta.rov);
					component_ids[i] = load_op->id;
				}
				else
					component_ids[i] = builder.createUndefinedConstant(extracted_id_type);
			}

			if (vectorized_load)
				constructed_id = component_ids[0];
			else
				constructed_id = impl.build_vector(extracted_id_type, component_ids, conservative_num_elements);
		}
		else
		{
			bool is_uav = builder.isStorageImageType(image_type_id);

			spv::Id loaded_id_type = builder.makeVectorType(extracted_id_type, 4);
			spv::Id sparse_code_id = 0;
			spv::Id sparse_loaded_id_type = 0;
			if (sparse)
				sparse_loaded_id_type = impl.get_struct_type({ extracted_id_type, loaded_id_type }, 0, "SparseTexel");

			bool first_load = true;
			for (unsigned i = 0; i < conservative_num_elements; i++)
			{
				if (is_vector || (access_mask & (1u << i)))
				{
					// There is no sane way to combine sparse feedback code, since it's completely opaque to application.
					// We could hypothetically return a vector of status code and deal with it magically, but let's not go there ...
					spv::Op opcode;
					if (is_uav)
						opcode = (sparse && first_load) ? spv::OpImageSparseRead : spv::OpImageRead;
					else
						opcode = (sparse && first_load) ? spv::OpImageSparseFetch : spv::OpImageFetch;

					Operation *loaded_op =
					    impl.allocate(opcode, (sparse && first_load) ? sparse_loaded_id_type : loaded_id_type);
					loaded_op->add_ids({ image_id, impl.build_offset(access.index_id, i) });

					add_vkmm_access_qualifiers(impl, loaded_op, meta.vkmm);
					impl.add(loaded_op, meta.rov);

					if (sparse && first_load)
					{
						auto *code_extract_op = impl.allocate(spv::OpCompositeExtract, extracted_id_type);
						code_extract_op->add_id(loaded_op->id);
						code_extract_op->add_literal(0);
						impl.add(code_extract_op);
						sparse_code_id = code_extract_op->id;

						Operation *extracted_op = impl.allocate(spv::OpCompositeExtract, extracted_id_type);
						extracted_op->add_id(loaded_op->id);
						extracted_op->add_literal(1);
						extracted_op->add_literal(0);
						impl.add(extracted_op);
						component_ids[i] = extracted_op->id;
					}
					else
					{
						Operation *extracted_op = impl.allocate(spv::OpCompositeExtract, extracted_id_type);
						extracted_op->add_id(loaded_op->id);
						extracted_op->add_literal(0);
						impl.add(extracted_op);
						component_ids[i] = extracted_op->id;
					}
					first_load = false;
				}
				else
					component_ids[i] = builder.createUndefinedConstant(builder.makeUintType(32));
			}

			if (sparse)
			{
				Operation *op = impl.allocate(spv::OpCompositeConstruct, instruction);

				if (need_cast)
				{
					for (unsigned i = 0; i < conservative_num_elements; i++)
					{
						auto *bitcast_op =
						    impl.allocate(spv::OpBitcast, impl.get_type_id(element_type));
						bitcast_op->add_id(component_ids[i]);
						impl.add(bitcast_op);
						component_ids[i] = bitcast_op->id;
					}
				}

				if (is_vector)
				{
					// vecsize == conservative_num_elements.
					constructed_id = impl.build_vector(impl.get_type_id(element_type), component_ids, conservative_num_elements);
					op->add_id(constructed_id);
				}
				else
				{
					for (unsigned i = 0; i < conservative_num_elements; i++)
						op->add_id(component_ids[i]);
					for (unsigned i = conservative_num_elements; i < 4; i++)
						op->add_id(builder.createUndefinedConstant(impl.get_type_id(element_type)));
				}
				op->add_id(sparse_code_id);
				impl.add(op);
			}
			else
			{
				constructed_id = impl.build_vector(extracted_id_type, component_ids, conservative_num_elements);
			}
		}

		if (!sparse)
		{
			if (need_cast)
			{
				spv::Id casted_id;

				if (type_needs_storage_16bit_cast(impl, element_type))
				{
					if (element_type->getTypeID() == llvm::Type::TypeID::HalfTyID)
					{
						Operation *bitcast_op = impl.allocate(
							spv::OpBitcast,
							impl.get_type_id(DXIL::ComponentType::F32, 1, conservative_num_elements));
						bitcast_op->add_id(constructed_id);
						impl.add(bitcast_op);
						casted_id = bitcast_op->id;

						Operation *narrow_op = impl.allocate(
							spv::OpFConvert,
							impl.get_type_id(DXIL::ComponentType::F16, 1, conservative_num_elements));
						narrow_op->add_id(casted_id);
						impl.add(narrow_op);
						casted_id = narrow_op->id;
					}
					else
					{
						Operation *narrow_op = impl.allocate(
							spv::OpUConvert,
							impl.get_type_id(DXIL::ComponentType::U16, 1, conservative_num_elements));
						narrow_op->add_id(constructed_id);
						impl.add(narrow_op);
						casted_id = narrow_op->id;
					}
				}
				else
				{
					Operation *op = impl.allocate(
						spv::OpBitcast, impl.build_vector_type(impl.get_type_id(element_type), conservative_num_elements));
					op->add_id(constructed_id);
					impl.add(op);
					casted_id = op->id;
				}

				impl.rewrite_value(instruction, casted_id);
			}
			else
				impl.rewrite_value(instruction, constructed_id);
		}

		access_meta.forced_composite = false;
	}
	else
	{
		bool is_uav = builder.isStorageImageType(image_type_id);

		auto effective_component_type = Converter::Impl::get_effective_typed_resource_type(meta.component_type);
		spv::Id texel_type = impl.get_type_id(effective_component_type, 1, 4);
		spv::Id sample_type;

		if (sparse)
			sample_type = impl.get_struct_type({ builder.makeUintType(32), texel_type }, 0, "SparseTexel");
		else
			sample_type = texel_type;

		spv::Op opcode;
		if (is_uav)
			opcode = sparse ? spv::OpImageSparseRead : spv::OpImageRead;
		else
			opcode = sparse ? spv::OpImageSparseFetch : spv::OpImageFetch;

		Operation *op = impl.allocate(opcode, instruction, sample_type);

		if (!sparse)
			impl.decorate_relaxed_precision(get_composite_element_type(instruction->getType()), op->id, true);

		op->add_ids({ image_id, access.index_id });
		add_vkmm_access_qualifiers(impl, op, meta.vkmm);
		impl.add(op, meta.rov);

		if (sparse)
			impl.repack_sparse_feedback(meta.component_type, 4, instruction, element_type);
		else
			impl.fixup_load_type_typed(meta.component_type, 4, instruction, element_type);
	}

	return true;
}

static bool emit_physical_buffer_store_instruction(Converter::Impl &impl, const llvm::CallInst *instruction,
                                                   const Converter::Impl::ResourceMeta &meta,
                                                   uint32_t alignment = 0, bool is_vector = false)
{
	auto &builder = impl.builder();

	const auto *data_type = instruction->getOperand(4)->getType();
	const auto *element_type = data_type;
	unsigned vecsize = 0;

	if (is_vector)
	{
		element_type = data_type->getVectorElementType();
		vecsize = data_type->getVectorNumElements();

		if (alignment == 0 && !get_constant_operand(instruction, 5, &alignment))
			return false;
	}
	else
	{
		uint32_t mask = 0;
		if (!get_constant_operand(instruction, 8, &mask))
			return false;
		if (alignment == 0 && !get_constant_operand(instruction, 9, &alignment))
			return false;
		vecsize = access_mask_to_vecsize(mask);
	}

	// If we can express this as a plain access chain, do so for clarity and ideally better perf.
	// If we cannot do it trivially, fallback to raw pointer arithmetic.
	spv::Id array_id = build_vectorized_physical_load_store_access(impl, instruction, vecsize, element_type);

	spv::Id physical_type_id;
	spv::Op value_cast_op;
	get_physical_load_store_cast_info(impl, element_type, physical_type_id, value_cast_op);

	spv::Id vec_type_id = physical_type_id;
	if (vecsize > 1)
		vec_type_id = builder.makeVectorType(physical_type_id, vecsize);

	auto scalar_alignment = get_type_scalar_alignment(impl, element_type);
	// Fixup broken DXIL.
	alignment = std::max<uint32_t>(alignment, scalar_alignment);

	auto tmp_ptr_meta = meta.physical_pointer_meta;
	tmp_ptr_meta.stride = array_id ? vecsize * scalar_alignment : 0;
	spv::Id ptr_type_id = impl.get_physical_pointer_block_type(vec_type_id, tmp_ptr_meta);

	if (tmp_ptr_meta.stride && (tmp_ptr_meta.stride & (tmp_ptr_meta.stride - 1)) == 0)
	{
		alignment = std::max<uint32_t>(alignment, tmp_ptr_meta.stride);

		// We can never infer more than 16 byte alignment due to D3D12 rules.
		// BAB is 16 byte aligned, and structured buffer alignment caps out at 16 byte for explicit offset API.
		alignment = std::min<uint32_t>(alignment, 16);
	}

	// Handle misaligned SRV/UAV root descriptors
	if (meta.force_scalar_alignment)
		alignment = scalar_alignment;

	spv::Id u64_ptr_id;
	if (array_id)
		u64_ptr_id = impl.get_id_for_value(instruction->getOperand(1));
	else
		u64_ptr_id = build_physical_pointer_address_for_raw_load_store(impl, instruction);

	emit_buffer_synchronization_validation(impl, instruction, BDAOperation::Store, is_vector);

	auto *ptr_bitcast_op = impl.allocate(spv::OpBitcast, ptr_type_id);
	ptr_bitcast_op->add_id(u64_ptr_id);
	impl.add(ptr_bitcast_op);

	auto *chain_op = impl.allocate(spv::OpInBoundsAccessChain,
								   builder.makePointer(spv::StorageClassPhysicalStorageBuffer, vec_type_id));
	chain_op->add_id(ptr_bitcast_op->id);
	chain_op->add_id(builder.makeUintConstant(0));
	if (array_id)
		chain_op->add_id(array_id);
	impl.add(chain_op);

	spv::Id vec_id = 0;

	// Leave intentionally uninitialized.
	spv::Id elems[DXIL::MaxLongVectorComponents];

	if (is_vector)
	{
		impl.register_externally_visible_write(instruction->getOperand(4));
		vec_id = impl.get_id_for_value(instruction->getOperand(4));
	}
	else
	{
		for (unsigned i = 0; i < 4; i++)
		{
			impl.register_externally_visible_write(instruction->getOperand(4 + i));
			elems[i] = impl.get_id_for_value(instruction->getOperand(4 + i));
		}
	}

	auto *store_op = impl.allocate(spv::OpStore);
	store_op->add_id(chain_op->id);

	// Technically unnecessary, but avoids causing shader cache churn.
	if (!vec_id)
		vec_id = impl.build_vector(physical_type_id, elems, vecsize);

	if (value_cast_op != spv::OpNop)
	{
		auto *op = impl.allocate(value_cast_op, vec_type_id);
		op->add_id(vec_id);
		impl.add(op);
		vec_id = op->id;
	}

	store_op->add_id(vec_id);
	store_op->add_literal(spv::MemoryAccessAlignedMask);
	store_op->add_literal(alignment);
	add_vkmm_access_qualifiers(impl, store_op, meta.vkmm);

	impl.add(store_op, meta.physical_pointer_meta.rov);

	return true;
}

bool emit_raw_buffer_load_instruction(Converter::Impl &impl, const llvm::CallInst *instruction, bool is_vector)
{
	DXIL::Op op = is_vector ? DXIL::Op::RawBufferVectorLoad : DXIL::Op::RawBufferLoad;
	if (emit_ags_buffer_load(impl, instruction, op))
		return true;
	if (emit_nvapi_buffer_load(impl, instruction, op))
		return true;

	if (!impl.composite_is_accessed(instruction))
		return true;

	spv::Id ptr_id = impl.get_id_for_value(instruction->getOperand(1));
	const auto &meta = impl.handle_to_resource_meta[ptr_id];

	if (meta.storage != spv::StorageClassPhysicalStorageBuffer)
	{
		auto *ret_component = get_composite_element_type(instruction->getType());

		if (ret_component->getTypeID() != llvm::Type::TypeID::FloatTyID &&
		    !(ret_component->getTypeID() == llvm::Type::TypeID::IntegerTyID &&
		      ret_component->getIntegerBitWidth() == 32) &&
		    meta.storage != spv::StorageClassStorageBuffer)
		{
			LOGE("16 or 64-bit RawBufferLoad on descriptors is only supported for SSBOs.\n");
			return false;
		}

		// Ignore the mask. We'll read too much, but robustness should take care of any OOB.
		return emit_buffer_load_instruction(impl, instruction, is_vector);
	}
	else
	{
		unsigned vecsize;

		if (is_vector)
		{
			vecsize = get_composite_element_count(instruction->getType());
		}
		else
		{
			uint32_t mask;
			if (!get_constant_operand(instruction, 4, &mask))
				return false;
			vecsize = access_mask_to_vecsize(mask);
		}

		return emit_physical_buffer_load_instruction(impl, instruction, meta, vecsize, 0, is_vector);
	}
}

static spv::Id emit_buffer_store_values_bitcast_vector(Converter::Impl &impl, const llvm::CallInst *instruction,
                                                       spv::Id *store_values, RawWidth raw_width,
                                                       bool ignore_bitcast)
{
	// Vector raw-buffer stores always target untyped buffers.
	const auto *data_type = instruction->getOperand(4)->getType();
	const auto *element_type = data_type->getVectorElementType();
	unsigned num_elements = data_type->getVectorNumElements();

	auto &builder = impl.builder();

	impl.register_externally_visible_write(instruction->getOperand(4));
	spv::Id vec_id = impl.get_id_for_value(instruction->getOperand(4));
	spv::Id cur_elem_type_id = impl.get_type_id(element_type);

	if (type_needs_storage_16bit_cast(impl, element_type))
	{
		if (element_type->getTypeID() == llvm::Type::TypeID::HalfTyID)
		{
			spv::Id f32_elem = builder.makeFloatType(32);
			Operation *op = impl.allocate(
			    spv::OpFConvert, builder.makeVectorType(f32_elem, num_elements));
			op->add_id(vec_id);
			vec_id = op->id;
			cur_elem_type_id = f32_elem;
			impl.add(op);

			if (!ignore_bitcast)
			{
				spv::Id u32_elem = builder.makeUintType(32);
				Operation *bitcast_op = impl.allocate(
				    spv::OpBitcast, builder.makeVectorType(u32_elem, num_elements));
				bitcast_op->add_id(vec_id);
				impl.add(bitcast_op);
				vec_id = bitcast_op->id;
				cur_elem_type_id = u32_elem;
			}
		}
		else
		{
			spv::Id u32_elem = builder.makeUintType(32);
			Operation *op = impl.allocate(
			    spv::OpUConvert, builder.makeVectorType(u32_elem, num_elements));
			op->add_id(vec_id);
			vec_id = op->id;
			cur_elem_type_id = u32_elem;
			impl.add(op);
		}
	}
	else if (!ignore_bitcast &&
	         element_type->getTypeID() != llvm::Type::TypeID::DoubleTyID &&
	         element_type->getTypeID() != llvm::Type::TypeID::IntegerTyID)
	{
		spv::Id u_elem = builder.makeUintType(raw_width_to_bits(raw_width));
		Operation *op = impl.allocate(
		    spv::OpBitcast, builder.makeVectorType(u_elem, num_elements));
		op->add_id(vec_id);
		vec_id = op->id;
		cur_elem_type_id = u_elem;
		impl.add(op);
	}

	if (store_values)
	{
		for (unsigned i = 0; i < num_elements; i++)
		{
			Operation *extract = impl.allocate(spv::OpCompositeExtract, cur_elem_type_id);
			extract->add_id(vec_id);
			extract->add_literal(i);
			impl.add(extract);
			store_values[i] = extract->id;
		}

		return 0;
	}
	else
	{
		return vec_id;
	}
}

static void emit_buffer_store_values_bitcast(Converter::Impl &impl, const llvm::CallInst *instruction,
                                             spv::Id *store_values, unsigned vecsize,
                                             RawWidth raw_width,
                                             bool is_typed, bool ignore_bitcast)
{
	auto *element_type = instruction->getOperand(4)->getType();
	auto &builder = impl.builder();

	for (unsigned i = 0; i < vecsize; i++)
	{
		impl.register_externally_visible_write(instruction->getOperand(4 + i));
		store_values[i] = impl.get_id_for_value(instruction->getOperand(4 + i));
		if (!is_typed)
		{
			// If we're storing to min16 types and we use native 16-bit in arithmetic,
			// we have to expand to 32-bit before storing :(
			// This will probably fall over with int vs uint, since we don't know how to sign-extend.
			if (type_needs_storage_16bit_cast(impl, element_type))
			{
				if (element_type->getTypeID() == llvm::Type::TypeID::HalfTyID)
				{
					Operation *op = impl.allocate(spv::OpFConvert, builder.makeFloatType(32));
					op->add_id(store_values[i]);
					store_values[i] = op->id;
					impl.add(op);

					if (!ignore_bitcast)
					{
						Operation *bitcast_op = impl.allocate(spv::OpBitcast, builder.makeUintType(32));
						bitcast_op->add_id(store_values[i]);
						impl.add(bitcast_op);
						store_values[i] = bitcast_op->id;
					}
				}
				else
				{
					// SConvert or UConvert, who knows. :)
					Operation *op = impl.allocate(spv::OpUConvert, builder.makeUintType(32));
					op->add_id(store_values[i]);
					store_values[i] = op->id;
					impl.add(op);
				}
			}
			else if (!ignore_bitcast &&
					 element_type->getTypeID() != llvm::Type::TypeID::DoubleTyID &&
					 element_type->getTypeID() != llvm::Type::TypeID::IntegerTyID)
			{
				Operation *op = impl.allocate(spv::OpBitcast, builder.makeUintType(raw_width_to_bits(raw_width)));
				op->add_id(store_values[i]);
				store_values[i] = op->id;
				impl.add(op);
			}
		}
	}
}

bool emit_buffer_store_instruction(Converter::Impl &impl, const llvm::CallInst *instruction, bool is_vector)
{
	auto &builder = impl.builder();
	spv::Id image_id = impl.get_id_for_value(instruction->getOperand(1));

	if (emit_ags_buffer_store(impl, instruction, image_id))
		return true;
	if (emit_nvapi_buffer_store(impl, instruction, image_id))
		return true;

	const auto &meta = impl.handle_to_resource_meta[image_id];

	if (meta.storage == spv::StorageClassPhysicalStorageBuffer)
	{
		// We don't more about alignment in SM 5.1 BufferStore.
		// We know the type must be 32-bit however ...
		// Might be possible to do some fancy analysis to deduce a better alignment.
		return emit_physical_buffer_store_instruction(impl, instruction, meta, 4, is_vector);
	}

	emit_buffer_synchronization_validation(impl, instruction, BDAOperation::Store, is_vector);

	auto *data_type = instruction->getOperand(4)->getType();
	auto *element_type = data_type;

	if (is_vector)
		element_type = data_type->getVectorElementType();

	// SSBO operations with min16* types are actually 32-bit.
	// We only get native 16-bit load-store with native_16bit_operations.
	bool is_typed = meta.kind == DXIL::ResourceKind::TypedBuffer;
	unsigned vecsize;

	if (is_vector)
		vecsize = data_type->getVectorNumElements();
	else
		vecsize = access_mask_to_vecsize(llvm::cast<llvm::ConstantInt>(instruction->getOperand(8))->getUniqueInteger().getZExtValue());

	auto width = get_buffer_access_bits_per_component(impl, meta.storage, element_type);

	bool raw_access_chain = buffer_access_is_raw_access_chain(impl, meta);

	// Intentionally leave uninitialized.
	spv::Id store_values[DXIL::MaxLongVectorComponents];

	if (raw_access_chain)
	{
		spv::Id vector_value_id = 0;
		if (is_vector)
			vector_value_id = emit_buffer_store_values_bitcast_vector(impl, instruction, nullptr, width, true);
		else
			emit_buffer_store_values_bitcast(impl, instruction, store_values, vecsize, width, false, true);

		auto raw = emit_raw_access_chain(impl, meta, instruction, element_type, vecsize);

		if (!vector_value_id)
			vector_value_id = impl.build_vector(raw.component_type_id, store_values, vecsize);

		auto *store_op = impl.allocate(spv::OpStore);
		store_op->add_id(raw.ptr_id);
		store_op->add_id(vector_value_id);
		store_op->add_literal(spv::MemoryAccessAlignedMask);
		store_op->add_literal(raw.alignment);
		add_vkmm_access_qualifiers(impl, store_op, meta.vkmm);

		impl.add(store_op);
		return true;
	}

	auto access = build_buffer_access(impl, instruction, 0, meta.index_offset_id,
	                                  element_type,
	                                  meta.storage != spv::StorageClassUniformConstant ? vecsize : 1u, false);

	RawType raw_type = element_type->getTypeID() == llvm::Type::TypeID::DoubleTyID ?
	                   RawType::Float : RawType::Integer;

	image_id = get_buffer_alias_handle(impl, meta, image_id, raw_type, width, access.raw_vec_size);
	bool vectorized_store = access.raw_vec_size != 1;

	// We could hoist the call to emit_buffer_store_values_bitcast,
	// but causes too much churn on shader deltas.
	if (is_vector && vectorized_store && meta.storage == spv::StorageClassStorageBuffer)
		store_values[0] = emit_buffer_store_values_bitcast_vector(impl, instruction, nullptr, width, false);
	else if (is_vector)
		emit_buffer_store_values_bitcast_vector(impl, instruction, store_values, width, false);
	else
		emit_buffer_store_values_bitcast(impl, instruction, store_values, vecsize, width, is_typed, false);

	if (is_typed)
	{
		spv::Id element_type_id = impl.get_type_id(data_type);

		// Deal with signed resource store.
		Operation *op = impl.allocate(spv::OpImageWrite);
		op->add_ids(
		    { image_id, access.index_id,
		      impl.fixup_store_type_typed(meta.component_type, 4, impl.build_vector(element_type_id, store_values, 4), element_type) });

		add_vkmm_access_qualifiers(impl, op, meta.vkmm);
		impl.add(op, meta.rov);
	}
	else if (meta.storage == spv::StorageClassStorageBuffer)
	{
		if (vectorized_store)
		{
			spv::Id elem_type_id = raw_type == RawType::Integer ?
			                       builder.makeUintType(raw_width_to_bits(width)) :
			                       builder.makeFloatType(raw_width_to_bits(width));

			vecsize = access.raw_vec_size;
			spv::Id vec_type_id = builder.makeVectorType(elem_type_id, vecsize);

			spv::Id vector_value_id;
			if (is_vector && vectorized_store)
				vector_value_id = store_values[0];
			else
				vector_value_id = impl.build_vector(elem_type_id, store_values, vecsize);

			Operation *chain_op = impl.allocate(
				spv::OpAccessChain, builder.makePointer(spv::StorageClassStorageBuffer, vec_type_id));

			chain_op->add_id(image_id);
			chain_op->add_id(builder.makeUintConstant(0));
			chain_op->add_id(access.index_id);
			impl.add(chain_op);

			if (meta.non_uniform)
				builder.addDecoration(chain_op->id, spv::DecorationNonUniform);

			Operation *store_op = impl.allocate(spv::OpStore);
			store_op->add_id(chain_op->id);
			store_op->add_id(vector_value_id);
			add_vkmm_access_qualifiers(impl, store_op, meta.vkmm);

			impl.add(store_op, meta.rov);
		}
		else
		{
			for (unsigned i = 0; i < vecsize; i++)
			{
				spv::Id elem_type_id = raw_type == RawType::Integer ?
									   builder.makeUintType(raw_width_to_bits(width)) :
									   builder.makeFloatType(raw_width_to_bits(width));

				Operation *chain_op = impl.allocate(
					spv::OpAccessChain, builder.makePointer(spv::StorageClassStorageBuffer, elem_type_id));
				chain_op->add_id(image_id);
				chain_op->add_id(builder.makeUintConstant(0));
				chain_op->add_id(impl.build_offset(access.index_id, i));
				impl.add(chain_op);

				if (meta.non_uniform)
					builder.addDecoration(chain_op->id, spv::DecorationNonUniform);

				Operation *store_op = impl.allocate(spv::OpStore);
				store_op->add_id(chain_op->id);
				store_op->add_id(store_values[i]);

				add_vkmm_access_qualifiers(impl, store_op, meta.vkmm);
				impl.add(store_op, meta.rov);
			}
		}
	}
	else
	{
		spv::Id splat_type_id = builder.makeVectorType(builder.makeUintType(32), 4);
		for (unsigned i = 0; i < vecsize; i++)
		{
			Operation *splat_op = impl.allocate(spv::OpCompositeConstruct, splat_type_id);
			splat_op->add_ids({ store_values[i], store_values[i], store_values[i], store_values[i] });
			impl.add(splat_op);

			Operation *op = impl.allocate(spv::OpImageWrite);
			op->add_ids({
				image_id,
				impl.build_offset(access.index_id, i),
				splat_op->id,
			});

			add_vkmm_access_qualifiers(impl, op, meta.vkmm);
			impl.add(op, meta.rov);
		}
	}

	if (is_typed)
		builder.addCapability(spv::CapabilityStorageImageWriteWithoutFormat);

	return true;
}

bool emit_raw_buffer_store_instruction(Converter::Impl &impl, const llvm::CallInst *instruction, bool is_vector)
{
	spv::Id ptr_id = impl.get_id_for_value(instruction->getOperand(1));

	if (emit_ags_buffer_store(impl, instruction, ptr_id))
		return true;
	if (emit_nvapi_buffer_store(impl, instruction, ptr_id))
		return true;

	const auto &meta = impl.handle_to_resource_meta[ptr_id];

	if (meta.storage != spv::StorageClassPhysicalStorageBuffer)
	{
		auto *store_type = instruction->getOperand(4)->getType();
		if (is_vector)
			store_type = store_type->getVectorElementType();

		if (store_type->getTypeID() != llvm::Type::TypeID::FloatTyID &&
		    !(store_type->getTypeID() == llvm::Type::TypeID::IntegerTyID && store_type->getIntegerBitWidth() == 32) &&
		    meta.storage != spv::StorageClassStorageBuffer)
		{
			LOGE("16 or 64-bit RawBufferStore on descriptors is only supported for SSBOs.\n");
			return false;
		}

		return emit_buffer_store_instruction(impl, instruction, is_vector);
	}
	else
		return emit_physical_buffer_store_instruction(impl, instruction, meta, 0, is_vector);
}

spv::Id emit_atomic_access_chain(Converter::Impl &impl,
                                 const Converter::Impl::ResourceMeta &meta,
                                 RawWidth width, spv::Id image_id, spv::Id coord,
                                 DXIL::ComponentType &component_type)
{
	auto &builder = impl.builder();
	Operation *counter_ptr_op = nullptr;
	component_type = raw_width_to_component_type(RawType::Integer, width);
	spv::Id var_id = get_buffer_alias_handle(impl, meta, meta.var_id, RawType::Integer, width, 1);
	if (meta.storage == spv::StorageClassPhysicalStorageBuffer)
	{
		spv::Id uint_type = builder.makeUintType(raw_width_to_bits(width));
		auto physical_pointer_meta = meta.physical_pointer_meta;
		physical_pointer_meta.stride = raw_width_to_bits(width) / 8;
		spv::Id ptr_type_id =
		    impl.get_physical_pointer_block_type(uint_type, physical_pointer_meta);

		auto *ptr_bitcast_op = impl.allocate(spv::OpBitcast, ptr_type_id);
		ptr_bitcast_op->add_id(image_id);
		impl.add(ptr_bitcast_op);

		counter_ptr_op = impl.allocate(spv::OpAccessChain,
		                               builder.makePointer(spv::StorageClassPhysicalStorageBuffer, uint_type));
		counter_ptr_op->add_ids({ ptr_bitcast_op->id, builder.makeUintConstant(0), coord });
	}
	else if (meta.storage == spv::StorageClassStorageBuffer)
	{
		counter_ptr_op =
		    impl.allocate(spv::OpAccessChain,
		                  builder.makePointer(spv::StorageClassStorageBuffer,
		                                      builder.makeUintType(raw_width_to_bits(width))));
		counter_ptr_op->add_ids({ var_id, builder.makeUintConstant(0), coord });
	}
	else
	{
		counter_ptr_op =
		    impl.allocate(spv::OpImageTexelPointer,
		                  builder.makePointer(spv::StorageClassImage, impl.get_type_id(meta.component_type, 1, 1)));
		counter_ptr_op->add_ids({ var_id, coord, builder.makeUintConstant(0) });
		component_type = meta.component_type;
	}
	impl.add(counter_ptr_op);

	return counter_ptr_op->id;
}

bool emit_atomic_binop_instruction(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	auto &builder = impl.builder();
	spv::Id image_id = impl.get_id_for_value(instruction->getOperand(1));
	const auto &meta = impl.handle_to_resource_meta[image_id];
	auto binop = static_cast<DXIL::AtomicBinOp>(
	    llvm::cast<llvm::ConstantInt>(instruction->getOperand(2))->getUniqueInteger().getZExtValue());

	emit_buffer_synchronization_validation(impl, instruction, BDAOperation::AtomicRMW, false);

	spv::Id coords[3] = {};
	uint32_t num_coords_full = 0, num_coords = 0;

	if (meta.kind == DXIL::ResourceKind::StructuredBuffer || meta.kind == DXIL::ResourceKind::RawBuffer ||
	    meta.kind == DXIL::ResourceKind::TypedBuffer)
	{
		auto access = build_buffer_access(impl, instruction, 1, meta.index_offset_id, instruction->getType(), 1, false);
		coords[0] = access.index_id;
		num_coords = 1;
		num_coords_full = 1;
	}
	else
	{
		if (!get_image_dimensions(impl, image_id, &num_coords_full, &num_coords))
			return false;

		if (num_coords_full > 3)
			return false;

		for (uint32_t i = 0; i < num_coords_full; i++)
			coords[i] = impl.get_id_for_value(instruction->getOperand(3 + i));
	}
	spv::Id coord = impl.build_vector(builder.makeUintType(32), coords, num_coords_full);

	auto width = get_buffer_access_bits_per_component(impl, meta.storage, instruction->getType());
	if (width == RawWidth::B64)
		builder.addCapability(spv::CapabilityInt64Atomics);

	DXIL::ComponentType component_type;
	spv::Id counter_ptr_id = emit_atomic_access_chain(impl, meta, width, image_id, coord, component_type);

	if (meta.non_uniform)
		builder.addDecoration(counter_ptr_id, spv::DecorationNonUniformEXT);

	spv::Op opcode;

	switch (binop)
	{
	case DXIL::AtomicBinOp::Exchange:
		opcode = spv::OpAtomicExchange;
		break;

	case DXIL::AtomicBinOp::IAdd:
		opcode = spv::OpAtomicIAdd;
		break;

	case DXIL::AtomicBinOp::And:
		opcode = spv::OpAtomicAnd;
		break;

	case DXIL::AtomicBinOp::Or:
		opcode = spv::OpAtomicOr;
		break;

	case DXIL::AtomicBinOp::Xor:
		opcode = spv::OpAtomicXor;
		break;

	case DXIL::AtomicBinOp::IMin:
		opcode = spv::OpAtomicSMin;
		break;

	case DXIL::AtomicBinOp::IMax:
		opcode = spv::OpAtomicSMax;
		break;

	case DXIL::AtomicBinOp::UMin:
		opcode = spv::OpAtomicUMin;
		break;

	case DXIL::AtomicBinOp::UMax:
		opcode = spv::OpAtomicUMax;
		break;

	// Internal extensions.
	case DXIL::AtomicBinOp::Load:
		opcode = spv::OpAtomicLoad;
		break;

	case DXIL::AtomicBinOp::Store:
		opcode = spv::OpAtomicStore;
		break;

	case DXIL::AtomicBinOp::Sub:
		opcode = spv::OpAtomicISub;
		break;

	default:
		return false;
	}

	Operation *op;

	if (opcode != spv::OpAtomicStore)
		op = impl.allocate(opcode, instruction, impl.get_type_id(component_type, 1, 1));
	else
		op = impl.allocate(opcode);

	op->add_id(counter_ptr_id);
	op->add_id(builder.getAtomicDeviceScopeId());
	op->add_id(builder.makeUintConstant(0));

	if (opcode != spv::OpAtomicLoad)
		op->add_id(impl.fixup_store_type_atomic(component_type, 1, impl.get_id_for_value(instruction->getOperand(6))));

	impl.add(op, meta.rov);

	impl.fixup_load_type_atomic(component_type, 1, instruction);
	return true;
}

bool emit_atomic_cmpxchg_instruction(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	auto &builder = impl.builder();
	spv::Id image_id = impl.get_id_for_value(instruction->getOperand(1));

	if (image_id == impl.ags.magic_ptr_id)
		return emit_magic_ags_instruction(impl, instruction);

	const auto &meta = impl.handle_to_resource_meta[image_id];

	emit_buffer_synchronization_validation(impl, instruction, BDAOperation::AtomicRMW, false);

	spv::Id coords[3] = {};
	uint32_t num_coords_full = 0, num_coords = 0;

	if (meta.kind == DXIL::ResourceKind::StructuredBuffer ||
	    meta.kind == DXIL::ResourceKind::RawBuffer ||
	    meta.kind == DXIL::ResourceKind::TypedBuffer)
	{
		auto access = build_buffer_access(impl, instruction, 0, meta.index_offset_id, instruction->getType(), 1, false);
		coords[0] = access.index_id;
		num_coords = 1;
		num_coords_full = 1;
	}
	else
	{
		if (!get_image_dimensions(impl, image_id, &num_coords_full, &num_coords))
			return false;

		if (num_coords_full > 3)
			return false;

		for (uint32_t i = 0; i < num_coords_full; i++)
			coords[i] = impl.get_id_for_value(instruction->getOperand(2 + i));
	}

	spv::Id coord = impl.build_vector(builder.makeUintType(32), coords, num_coords_full);

	auto width = get_buffer_access_bits_per_component(impl, meta.storage, instruction->getType());
	if (width == RawWidth::B64)
		builder.addCapability(spv::CapabilityInt64Atomics);

	DXIL::ComponentType component_type;
	spv::Id counter_ptr_id = emit_atomic_access_chain(impl, meta, width, image_id, coord, component_type);

	if (meta.non_uniform)
		builder.addDecoration(counter_ptr_id, spv::DecorationNonUniformEXT);

	Operation *op =
	    impl.allocate(spv::OpAtomicCompareExchange, instruction, impl.get_type_id(component_type, 1, 1));

	spv::Id comparison_id = impl.get_id_for_value(instruction->getOperand(5));
	spv::Id new_value_id = impl.get_id_for_value(instruction->getOperand(6));
	comparison_id = impl.fixup_store_type_atomic(component_type, 1, comparison_id);
	new_value_id = impl.fixup_store_type_atomic(component_type, 1, new_value_id);

	op->add_id(counter_ptr_id);
	op->add_id(builder.getAtomicDeviceScopeId());
	op->add_id(builder.makeUintConstant(0));
	op->add_id(builder.makeUintConstant(0));
	op->add_id(new_value_id);
	op->add_id(comparison_id);
	impl.add(op, meta.rov);
	impl.fixup_load_type_atomic(component_type, 1, instruction);
	return true;
}

bool emit_buffer_update_counter_instruction(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	auto &builder = impl.builder();
	spv::Id image_id = impl.get_id_for_value(instruction->getOperand(1));

	if (emit_nvapi_buffer_update_counter(impl, instruction, image_id))
		return true;

	const auto &meta = impl.handle_to_resource_meta[image_id];
	int direction = llvm::cast<llvm::ConstantInt>(instruction->getOperand(2))->getUniqueInteger().getSExtValue();

	if (meta.counter_storage == spv::StorageClassPhysicalStorageBuffer)
	{
		spv::Id func_id = impl.spirv_module.get_helper_call_id(HelperCall::RobustAtomicCounter);
		auto *op = impl.allocate(spv::OpFunctionCall, instruction);
		op->add_id(func_id);
		op->add_id(meta.counter_var_id);
		op->add_id(builder.makeUintConstant(direction));
		op->add_id(builder.makeUintConstant(direction < 0 ? -1u : 0u));
		impl.add(op, meta.rov);
	}
	else
	{
		spv::Id ptr_id;

		if (meta.counter_storage == spv::StorageClassUniformConstant)
		{
			auto *counter_ptr_op = impl.allocate(spv::OpImageTexelPointer,
			                                     builder.makePointer(spv::StorageClassImage, builder.makeUintType(32)));

			counter_ptr_op->add_id(meta.counter_var_id);
			counter_ptr_op->add_id(builder.makeUintConstant(0));
			counter_ptr_op->add_id(builder.makeUintConstant(0));

			if (meta.non_uniform)
				builder.addDecoration(counter_ptr_op->id, spv::DecorationNonUniformEXT);
			impl.add(counter_ptr_op);
			ptr_id = counter_ptr_op->id;
		}
		else
		{
			ptr_id = meta.counter_var_id;
		}

		auto *op = impl.allocate(spv::OpAtomicIAdd, instruction);

		op->add_id(ptr_id);
		op->add_id(builder.getAtomicDeviceScopeId());
		op->add_id(builder.makeUintConstant(0));
		op->add_id(builder.makeUintConstant(direction));
		impl.add(op, meta.rov);

		spv::Id result_id = op->id;

		if (direction < 0)
		{
			op = impl.allocate(spv::OpISub, builder.makeUintType(32));
			op->add_ids({ result_id, builder.makeUintConstant(1) });
			impl.add(op);
			impl.rewrite_value(instruction, op->id);
		}
	}

	return true;
}

} // namespace dxil_spv
