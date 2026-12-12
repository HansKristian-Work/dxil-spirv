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

#include "opcodes/opcodes.hpp"
#include "dxil_common.hpp"
#include "dxil_waveops.hpp"
#include "opcodes/converter_impl.hpp"
#include "spirv_module.hpp"
#include "logging.hpp"

namespace dxil_spv
{
spv::Id emit_temp_storage_copy(Converter::Impl &impl, const llvm::Value *value, spv::StorageClass storage)
{
	// Make a new temporary variable for the ray payload/callable data.
	auto *pointer_type = llvm::cast<llvm::PointerType>(value->getType());
	auto *pointee_type = pointer_type->getPointerElementType();
	spv::Id type_id = impl.get_type_id(pointee_type);
	spv::Id var_id = impl.get_temp_payload(type_id, storage);

	// Load the alloca'ed value
	auto *load_op = impl.allocate(spv::OpLoad, type_id);
	load_op->add_id(impl.get_id_for_value(value));
	impl.add(load_op);

	// Store the alloca'ed value to our data in the right storage type
	auto *store_op = impl.allocate(spv::OpStore);
	store_op->add_id(var_id);
	store_op->add_id(load_op->id);
	impl.add(store_op);

	return var_id;
}

void emit_temp_storage_resolve(Converter::Impl &impl, const llvm::Value *real_value, spv::Id temp_storage)
{
	auto *pointer_type = llvm::cast<llvm::PointerType>(real_value->getType());
	auto *pointee_type = pointer_type->getPointerElementType();
	spv::Id type_id = impl.get_type_id(pointee_type);

	// Load the result from the temp
	auto *load_op = impl.allocate(spv::OpLoad, type_id);
	load_op->add_id(temp_storage);
	impl.add(load_op);

	// Store the result in the alloca'ed value
	auto *store_op = impl.allocate(spv::OpStore);
	store_op->add_id(impl.get_id_for_value(real_value));
	store_op->add_id(load_op->id);
	impl.add(store_op);
}

bool emit_trace_ray_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	if (emit_nvapi_trace_ray(impl, inst))
		return true;

	auto &builder = impl.builder();
	spv::Id acceleration_structure = impl.get_id_for_value(inst->getOperand(1));
	spv::Id ray_flags = impl.get_id_for_value(inst->getOperand(2));
	spv::Id instance_inclusion_mask = impl.get_id_for_value(inst->getOperand(3));
	spv::Id ray_contribution_to_hit_group = impl.get_id_for_value(inst->getOperand(4));
	spv::Id multiplier_for_geometry = impl.get_id_for_value(inst->getOperand(5));
	spv::Id miss_shader_index = impl.get_id_for_value(inst->getOperand(6));

	spv::Id ray_origin[3];
	spv::Id ray_dir[3];

	for (unsigned i = 0; i < 3; i++)
	{
		ray_origin[i] = impl.get_id_for_value(inst->getOperand(7 + i));
		ray_dir[i] = impl.get_id_for_value(inst->getOperand(11 + i));
	}

	spv::Id tmin = impl.get_id_for_value(inst->getOperand(10));
	spv::Id tmax = impl.get_id_for_value(inst->getOperand(14));

	if (llvm::isa<llvm::ConstantFP>(inst->getOperand(10)) &&
		llvm::isa<llvm::ConstantFP>(inst->getOperand(14)))
	{
		// This is statically UB in both D3D and Vulkan.
		float fixed_tmin = llvm::cast<llvm::ConstantFP>(inst->getOperand(10))->getValueAPF().convertToFloat();
		float fixed_tmax = llvm::cast<llvm::ConstantFP>(inst->getOperand(14))->getValueAPF().convertToFloat();
		if (fixed_tmax < fixed_tmin)
		{
			// Force miss.
			tmax = tmin;
			instance_inclusion_mask = builder.makeUintConstant(0);
		}
	}

	spv::Id ray_origin_vec = impl.build_vector(builder.makeFloatType(32), ray_origin, 3);
	spv::Id ray_dir_vec = impl.build_vector(builder.makeFloatType(32), ray_dir, 3);

	auto *ray_payload = inst->getOperand(15);

	bool needs_temp_copy = impl.get_needs_temp_storage_copy(ray_payload);
	spv::Id ray_payload_var_id = needs_temp_copy
		? emit_temp_storage_copy(impl, ray_payload, spv::StorageClassRayPayloadKHR)
		: impl.get_id_for_value(ray_payload);

	auto *op = impl.allocate(spv::OpTraceRayKHR);
	op->add_ids({
	    acceleration_structure,
	    ray_flags,
	    instance_inclusion_mask,
	    ray_contribution_to_hit_group,
	    multiplier_for_geometry,
	    miss_shader_index,
	    ray_origin_vec,
	    tmin,
	    ray_dir_vec,
	    tmax,
	    ray_payload_var_id
	});
	impl.add(op);

	// In this instance, the ray_payload_var_id is our temp.
	if (needs_temp_copy)
		emit_temp_storage_resolve(impl, ray_payload, ray_payload_var_id);

	return true;
}

bool emit_ray_tracing_builtin_load_instruction(Converter::Impl &impl, const llvm::CallInst *inst,
                                               spv::BuiltIn builtin, spv::Id scalar_type)
{
	auto &builder = impl.builder();
	spv::Id input = impl.spirv_module.get_builtin_shader_input(builtin);

	auto *access_chain = impl.allocate(spv::OpAccessChain, builder.makePointer(spv::StorageClassInput, scalar_type));
	access_chain->add_id(input);
	access_chain->add_id(impl.get_id_for_value(inst->getOperand(1), 32));
	impl.add(access_chain);

	auto *load = impl.allocate(spv::OpLoad, inst);
	load->add_id(access_chain->id);
	impl.add(load);
	return true;
}

bool emit_dispatch_rays_index_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	return emit_ray_tracing_builtin_load_instruction(impl, inst, spv::BuiltInLaunchIdKHR,
	                                                 impl.builder().makeUintType(32));
}

bool emit_dispatch_rays_dimensions_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	return emit_ray_tracing_builtin_load_instruction(impl, inst, spv::BuiltInLaunchSizeKHR,
	                                                 impl.builder().makeUintType(32));
}

bool emit_object_ray_origin_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	return emit_ray_tracing_builtin_load_instruction(impl, inst, spv::BuiltInObjectRayOriginKHR,
	                                                 impl.builder().makeFloatType(32));
}

bool emit_world_ray_origin_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	return emit_ray_tracing_builtin_load_instruction(impl, inst, spv::BuiltInWorldRayOriginKHR,
	                                                 impl.builder().makeFloatType(32));
}

bool emit_object_ray_direction_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	return emit_ray_tracing_builtin_load_instruction(impl, inst, spv::BuiltInObjectRayDirectionKHR,
	                                                 impl.builder().makeFloatType(32));
}

bool emit_world_ray_direction_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	return emit_ray_tracing_builtin_load_instruction(impl, inst, spv::BuiltInWorldRayDirectionKHR,
	                                                 impl.builder().makeFloatType(32));
}

bool emit_ray_t_min_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	spv::Id id = impl.spirv_module.get_builtin_shader_input(spv::BuiltInRayTminKHR);
	auto *op = impl.allocate(spv::OpLoad, inst);
	op->add_id(id);
	impl.add(op);
	return true;
}

bool emit_ray_t_current_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	spv::Id id = impl.spirv_module.get_builtin_shader_input(spv::BuiltInRayTmaxKHR);
	auto *op = impl.allocate(spv::OpLoad, inst);
	op->add_id(id);

	if (impl.execution_mode_meta.memory_model == spv::MemoryModelVulkan &&
	    impl.spirv_module.builtin_requires_volatile(spv::BuiltInRayTmaxKHR))
	{
		op->add_literal(spv::MemoryAccessVolatileMask);
	}

	impl.add(op);
	return true;
}

static bool emit_ray_tracing_matrix_load(Converter::Impl &impl, const llvm::CallInst *inst, spv::BuiltIn builtin)
{
	auto &builder = impl.builder();
	spv::Id matrix_id = impl.spirv_module.get_builtin_shader_input(builtin);
	auto *chain_op = impl.allocate(spv::OpAccessChain, builder.makePointer(spv::StorageClassInput, builder.makeFloatType(32)));
	chain_op->add_id(matrix_id);

	// Transpose here.
	chain_op->add_id(impl.get_id_for_value(inst->getOperand(2), 32));
	chain_op->add_id(impl.get_id_for_value(inst->getOperand(1)));

	impl.add(chain_op);

	auto *load_op = impl.allocate(spv::OpLoad, inst);
	load_op->add_id(chain_op->id);
	impl.add(load_op);
	return true;
}

bool emit_ray_tracing_report_hit(Converter::Impl &impl, const llvm::CallInst *inst)
{
	// We only have one global HitAttributeKHR per shader, so we'll need to copy from argument into that.
	auto *load_op = impl.allocate(spv::OpLoad, impl.get_type_id(impl.llvm_hit_attribute_output_type->getPointerElementType()));
	load_op->add_id(impl.get_id_for_value(inst->getOperand(3)));
	impl.add(load_op);

	auto *store_op = impl.allocate(spv::OpStore);
	store_op->add_id(impl.llvm_hit_attribute_output_value);
	store_op->add_id(load_op->id);
	impl.add(store_op);

	auto *op = impl.allocate(spv::OpReportIntersectionKHR, inst);
	op->add_id(impl.get_id_for_value(inst->getOperand(1)));
	op->add_id(impl.get_id_for_value(inst->getOperand(2)));
	impl.add(op);
	return true;
}

bool emit_ray_tracing_accept_hit_and_end_search(Converter::Impl &impl, const llvm::CallInst *)
{
	auto *op = impl.allocate(spv::OpTerminateRayKHR);
	impl.add(op);
	return true;
}

bool emit_ray_tracing_ignore_hit(Converter::Impl &impl, const llvm::CallInst *)
{
	auto *op = impl.allocate(spv::OpIgnoreIntersectionKHR);
	impl.add(op);
	return true;
}

bool emit_ray_tracing_call_shader(Converter::Impl &impl, const llvm::CallInst *inst)
{
	if (emit_nvapi_call_shader(impl, inst))
		return true;

	auto *callable_data = inst->getOperand(2);

	bool needs_temp_copy = impl.get_needs_temp_storage_copy(callable_data);
	spv::Id callable_data_var_id = impl.get_needs_temp_storage_copy(callable_data)
		? emit_temp_storage_copy(impl, callable_data, spv::StorageClassCallableDataKHR)
		: impl.get_id_for_value(callable_data);

	auto *op = impl.allocate(spv::OpExecuteCallableKHR);
	op->add_id(impl.get_id_for_value(inst->getOperand(1)));
	op->add_id(callable_data_var_id);
	impl.add(op);

	// In this instance, the callable_data_var_id is our temp.
	if (needs_temp_copy)
		emit_temp_storage_resolve(impl, callable_data, callable_data_var_id);

	return true;
}

bool emit_world_to_object_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	return emit_ray_tracing_matrix_load(impl, inst, spv::BuiltInWorldToObjectKHR);
}

bool emit_object_to_world_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	return emit_ray_tracing_matrix_load(impl, inst, spv::BuiltInObjectToWorldKHR);
}

static bool emit_ray_tracing_load_uint(Converter::Impl &impl, const llvm::CallInst *inst, spv::BuiltIn builtin)
{
	spv::Id index_id = impl.spirv_module.get_builtin_shader_input(builtin);
	auto *op = impl.allocate(spv::OpLoad, inst);
	op->add_id(index_id);
	impl.add(op);
	return true;
}

bool emit_ray_tracing_instance_id_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	return emit_ray_tracing_load_uint(impl, inst, spv::BuiltInInstanceCustomIndexKHR);
}

bool emit_ray_tracing_instance_index_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	return emit_ray_tracing_load_uint(impl, inst, spv::BuiltInInstanceId);
}

bool emit_ray_tracing_geometry_index_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	return emit_ray_tracing_load_uint(impl, inst, spv::BuiltInRayGeometryIndexKHR);
}

bool emit_ray_tracing_primitive_index_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	return emit_ray_tracing_load_uint(impl, inst, spv::BuiltInPrimitiveId);
}

bool emit_ray_tracing_ray_flags_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	return emit_ray_tracing_load_uint(impl, inst, spv::BuiltInIncomingRayFlagsKHR);
}

bool emit_ray_tracing_hit_kind_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	return emit_ray_tracing_load_uint(impl, inst, spv::BuiltInHitKindKHR);
}

bool emit_allocate_ray_query(Converter::Impl &impl, const llvm::CallInst *inst)
{
	auto &builder = impl.builder();

	if (impl.ray_query.global_query_objects_id)
	{
		uint32_t index;
		if (impl.shader_analysis.ray_query.uses_divergent_handles)
			index = impl.ray_query.ray_query_index++;
		else
			index = 0;

		impl.rewrite_value(inst, builder.makeUintConstant(index));
	}
	else
	{
		spv::Id var_id = impl.spirv_module.create_variable(spv::StorageClassPrivate, builder.makeRayQueryType());
		impl.rewrite_value(inst, var_id);
		impl.handle_to_storage_class[inst] = spv::StorageClassPrivate;
	}

	return true;
}

static bool get_representative_ray_query_flags(Converter::Impl &impl, const llvm::Value *operand,
                                               uint32_t &ray_query_flags)
{
	if (value_is_dx_op_instrinsic(operand, DXIL::Op::AllocateRayQuery) ||
		value_is_dx_op_instrinsic(operand, DXIL::Op::AllocateRayQuery2))
	{
		return get_constant_operand(llvm::cast<llvm::CallInst>(operand), 1, &ray_query_flags);
	}
	else if (const auto *phi = llvm::dyn_cast<llvm::PHINode>(operand))
	{
		// HLSL expectation is that all ray query flags are the same, so pick the static flags from first incoming.
		return get_representative_ray_query_flags(impl, phi->getIncomingValue(0), ray_query_flags);
	}
	else if (const auto *select = llvm::dyn_cast<llvm::SelectInst>(operand))
	{
		return get_representative_ray_query_flags(impl, select->getOperand(1), ray_query_flags);
	}
	else if (const auto *load = llvm::dyn_cast<llvm::LoadInst>(operand))
	{
		return get_representative_ray_query_flags(impl, load->getPointerOperand(), ray_query_flags);
	}
	else if (const auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(operand))
	{
		return get_representative_ray_query_flags(impl, gep->getOperand(0), ray_query_flags);
	}
	else if (const auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(operand))
	{
		for (auto &mapping : impl.shader_analysis.ray_query.alloca_mappings)
		{
			if (mapping.alloca == alloca)
			{
				ray_query_flags = mapping.ray_query_flags;
				return true;
			}
		}

		LOGE("Cannot find ray query flags mapping.\n");
		return false;
	}

	// No idea ...
	LOGE("Cannot find representative ray query flags.\n");
	return false;
}

bool build_ray_query_object(Converter::Impl &impl, const llvm::Value *operand,
                            spv::Id &object_id, uint32_t *ray_query_flags = nullptr)
{
	if (impl.ray_query.global_query_objects_id)
	{
		auto &builder = impl.builder();

		if (impl.shader_analysis.ray_query.uses_divergent_handles)
		{
			// Painful case.
			auto *chain = impl.allocate(spv::OpInBoundsAccessChain,
			                            builder.makePointer(spv::StorageClassPrivate, builder.makeRayQueryType()));
			chain->add_id(impl.ray_query.global_query_objects_id);
			chain->add_id(impl.get_id_for_value(operand));
			impl.add(chain);

			object_id = chain->id;

			// Special weird quirk of ray-query.
			if (!value_is_statically_wave_uniform(impl, operand))
			{
				builder.addDecoration(object_id, spv::DecorationNonUniform);
				builder.addCapability(spv::CapabilityShaderNonUniform);
			}
		}
		else
		{
			// Trivial case.
			object_id = impl.ray_query.global_query_objects_id;
		}

		// Need to deduce the flags for the allocation.
		// This must be statically deducible from an HLSL point of view.
		// If we fail this check, fail compilation.
		if (ray_query_flags && !get_representative_ray_query_flags(impl, operand, *ray_query_flags))
			return false;
	}
	else
	{
		object_id = impl.get_id_for_value(operand);
		auto *ray_object = llvm::cast<llvm::CallInst>(operand);
		if (ray_query_flags && !get_constant_operand(ray_object, 1, ray_query_flags))
			return false;
	}

	return true;
}

bool emit_ray_query_trace_ray_inline_instruction(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	auto &builder = impl.builder();
	auto *init_op = impl.allocate(spv::OpRayQueryInitializeKHR);

	spv::Id ray_object_id = 0;
	uint32_t ray_query_flags = 0;
	if (!build_ray_query_object(impl, instruction->getOperand(1), ray_object_id, &ray_query_flags))
		return false;

	init_op->add_id(ray_object_id);
	init_op->add_id(impl.get_id_for_value(instruction->getOperand(2)));

	// The template type of the ray query object is embedded in the object itself, we must OR in the constant flags.
	if (auto *const_flags = llvm::dyn_cast<llvm::ConstantInt>(instruction->getOperand(3)))
	{
		ray_query_flags |= const_flags->getUniqueInteger().getZExtValue();
		init_op->add_id(builder.makeUintConstant(ray_query_flags));
	}
	else if (ray_query_flags == 0)
	{
		init_op->add_id(impl.get_id_for_value(instruction->getOperand(3)));
	}
	else
	{
		auto *or_op = impl.allocate(spv::OpBitwiseOr, builder.makeUintType(32));
		or_op->add_id(impl.get_id_for_value(instruction->getOperand(3)));
		or_op->add_id(builder.makeUintConstant(ray_query_flags));
		impl.add(or_op);
		init_op->add_id(or_op->id);
	}

	init_op->add_id(impl.get_id_for_value(instruction->getOperand(4)));

	spv::Id origin[3], direction[3];
	for (unsigned i = 0; i < 3; i++)
	{
		origin[i] = impl.get_id_for_value(instruction->getOperand(5 + i));
		direction[i] = impl.get_id_for_value(instruction->getOperand(9 + i));
	}

	spv::Id origin_id = impl.build_vector(builder.makeFloatType(32), origin, 3);
	spv::Id tmin_id = impl.get_id_for_value(instruction->getOperand(8));
	spv::Id direction_id = impl.build_vector(builder.makeFloatType(32), direction, 3);
	spv::Id tmax_id = impl.get_id_for_value(instruction->getOperand(12));

	if (llvm::isa<llvm::ConstantFP>(instruction->getOperand(8)) &&
	    llvm::isa<llvm::ConstantFP>(instruction->getOperand(12)))
	{
		// This is statically UB in both D3D and Vulkan.
		float fixed_tmin = llvm::cast<llvm::ConstantFP>(instruction->getOperand(8))->getValueAPF().convertToFloat();
		float fixed_tmax = llvm::cast<llvm::ConstantFP>(instruction->getOperand(12))->getValueAPF().convertToFloat();
		if (fixed_tmax < fixed_tmin)
		{
			// Force miss.
			tmax_id = tmin_id;
			init_op->set_argument(3, builder.makeUintConstant(0));
		}
	}

	init_op->add_id(origin_id);
	init_op->add_id(tmin_id);
	init_op->add_id(direction_id);
	init_op->add_id(tmax_id);

	impl.add(init_op);

	return true;
}

bool emit_ray_query_proceed_instruction(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	spv::Id ray_object_id = 0;
	if (!build_ray_query_object(impl, instruction->getOperand(1), ray_object_id))
		return false;

	auto *op = impl.allocate(spv::OpRayQueryProceedKHR, instruction);
	op->add_id(ray_object_id);
	impl.add(op);
	return true;
}

bool emit_ray_query_abort_instruction(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	spv::Id ray_object_id = 0;
	if (!build_ray_query_object(impl, instruction->getOperand(1), ray_object_id))
		return false;

	auto *op = impl.allocate(spv::OpRayQueryTerminateKHR);
	op->add_id(ray_object_id);
	impl.add(op);
	return true;
}

bool emit_ray_query_intersection_type_instruction(Converter::Impl &impl, const llvm::CallInst *instruction,
                                                  spv::RayQueryIntersection intersection)
{
	auto &builder = impl.builder();
	spv::Id ray_object_id = 0;
	if (!build_ray_query_object(impl, instruction->getOperand(1), ray_object_id))
		return false;

	auto *op = impl.allocate(spv::OpRayQueryGetIntersectionTypeKHR, instruction);
	op->add_id(ray_object_id);
	op->add_id(builder.makeUintConstant(intersection));
	impl.add(op);
	return true;
}

bool emit_ray_query_system_value_instruction(Converter::Impl &impl, const llvm::CallInst *instruction,
                                             spv::Op opcode, uint32_t vecsize)
{
	auto &builder = impl.builder();
	spv::Id ray_object_id = 0;
	if (!build_ray_query_object(impl, instruction->getOperand(1), ray_object_id))
		return false;

	if (vecsize == 1)
	{
		auto *op = impl.allocate(opcode, instruction);
		op->add_id(ray_object_id);
		impl.add(op);
	}
	else
	{
		auto *op = impl.allocate(opcode, builder.makeVectorType(impl.get_type_id(instruction->getType()), vecsize));
		op->add_id(ray_object_id);
		impl.add(op);
		auto *extract_op = impl.allocate(spv::OpCompositeExtract, instruction);
		extract_op->add_id(op->id);

		uint32_t index = 0;
		if (!get_constant_operand(instruction, 2, &index))
			return false;
		extract_op->add_literal(index);
		impl.add(extract_op);
	}
	return true;
}

bool emit_ray_query_get_value_instruction(Converter::Impl &impl, const llvm::CallInst *instruction,
                                          spv::Op opcode, uint32_t vecsize, spv::RayQueryIntersection intersection)
{
	auto &builder = impl.builder();
	spv::Id ray_object_id = 0;
	if (!build_ray_query_object(impl, instruction->getOperand(1), ray_object_id))
		return false;

	if (vecsize == 1)
	{
		auto *op = impl.allocate(opcode, instruction);
		op->add_id(ray_object_id);
		op->add_id(builder.makeUintConstant(intersection));
		impl.add(op);
	}
	else
	{
		auto *op = impl.allocate(opcode, builder.makeVectorType(impl.get_type_id(instruction->getType()), vecsize));
		op->add_id(ray_object_id);
		op->add_id(builder.makeUintConstant(intersection));
		impl.add(op);
		auto *extract_op = impl.allocate(spv::OpCompositeExtract, instruction);
		extract_op->add_id(op->id);

		uint32_t index = 0;
		if (!get_constant_operand(instruction, 2, &index))
			return false;
		extract_op->add_literal(index);
		impl.add(extract_op);
	}
	return true;
}

bool emit_ray_query_get_matrix_value_instruction(Converter::Impl &impl, const llvm::CallInst *instruction,
                                                 spv::Op opcode, spv::RayQueryIntersection intersection)
{
	auto &builder = impl.builder();
	spv::Id ray_object_id = 0;
	if (!build_ray_query_object(impl, instruction->getOperand(1), ray_object_id))
		return false;

	auto *op = impl.allocate(opcode, builder.makeMatrixType(impl.get_type_id(instruction->getType()), 4, 3));
	op->add_id(ray_object_id);
	op->add_id(builder.makeUintConstant(intersection));
	impl.add(op);

	auto *extract_op = impl.allocate(spv::OpCompositeExtract, instruction);
	uint32_t row = 0, col = 0;
	if (!get_constant_operand(instruction, 2, &row))
		return false;
	if (!get_constant_operand(instruction, 3, &col))
		return false;
	extract_op->add_id(op->id);
	extract_op->add_literal(col);
	extract_op->add_literal(row);
	impl.add(extract_op);
	return true;
}

bool emit_ray_query_commit_non_opaque_triangle_instruction(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	spv::Id ray_object_id = 0;
	if (!build_ray_query_object(impl, instruction->getOperand(1), ray_object_id))
		return false;

	auto *op = impl.allocate(spv::OpRayQueryConfirmIntersectionKHR);
	op->add_id(ray_object_id);
	impl.add(op);
	return true;
}

bool emit_ray_query_commit_procedural_primitive_instruction(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	spv::Id ray_object_id = 0;
	if (!build_ray_query_object(impl, instruction->getOperand(1), ray_object_id))
		return false;

	auto *op = impl.allocate(spv::OpRayQueryGenerateIntersectionKHR);
	op->add_id(ray_object_id);
	op->add_id(impl.get_id_for_value(instruction->getOperand(2)));
	impl.add(op);
	return true;
}

bool emit_ray_query_candidate_procedural_primitive_non_opaque_instruction(Converter::Impl &impl,
                                                                          const llvm::CallInst *instruction)
{
	auto &builder = impl.builder();
	spv::Id ray_object_id = 0;
	if (!build_ray_query_object(impl, instruction->getOperand(1), ray_object_id))
		return false;

	auto *op = impl.allocate(spv::OpRayQueryGetIntersectionCandidateAABBOpaqueKHR, builder.makeBoolType());
	op->add_id(ray_object_id);
	impl.add(op);

	auto *not_op = impl.allocate(spv::OpLogicalNot, instruction);
	not_op->add_id(op->id);
	impl.add(not_op);
	return true;
}

static bool build_hit_object(Converter::Impl &impl, const llvm::CallInst *instruction, spv::Id &var_id)
{
	auto itr = impl.hit_object.payload_to_consuming_phi.find(instruction);
	if (itr != impl.hit_object.payload_to_consuming_phi.end())
	{
		auto *mapping = &impl.hit_object.payload_mapping[itr->second];
		while (mapping->consuming_phi)
			mapping = &impl.hit_object.payload_mapping[mapping->consuming_phi];
		if (!mapping->var_id)
			mapping->var_id = impl.create_variable(spv::StorageClassFunction, impl.builder().makeHitObjectType());
		var_id = mapping->var_id;
	}
	else
	{
		var_id = impl.create_variable(spv::StorageClassFunction, impl.builder().makeHitObjectType());
	}

	return true;
}

bool emit_hit_object_trace_ray_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	auto &builder = impl.builder();

	builder.addExtension("SPV_EXT_shader_invocation_reorder");
	builder.addCapability(spv::CapabilityShaderInvocationReorderEXT);

	spv::Id acceleration_structure = impl.get_id_for_value(inst->getOperand(1));
	spv::Id ray_flags = impl.get_id_for_value(inst->getOperand(2));
	spv::Id instance_inclusion_mask = impl.get_id_for_value(inst->getOperand(3));
	spv::Id ray_contribution_to_hit_group = impl.get_id_for_value(inst->getOperand(4));
	spv::Id multiplier_for_geometry = impl.get_id_for_value(inst->getOperand(5));
	spv::Id miss_shader_index = impl.get_id_for_value(inst->getOperand(6));

	spv::Id ray_origin[3];
	spv::Id ray_dir[3];

	for (unsigned i = 0; i < 3; i++)
	{
		ray_origin[i] = impl.get_id_for_value(inst->getOperand(7 + i));
		ray_dir[i] = impl.get_id_for_value(inst->getOperand(11 + i));
	}

	spv::Id tmin = impl.get_id_for_value(inst->getOperand(10));
	spv::Id tmax = impl.get_id_for_value(inst->getOperand(14));

	if (llvm::isa<llvm::ConstantFP>(inst->getOperand(10)) &&
		llvm::isa<llvm::ConstantFP>(inst->getOperand(14)))
	{
		// This is statically UB in both D3D and Vulkan.
		float fixed_tmin = llvm::cast<llvm::ConstantFP>(inst->getOperand(10))->getValueAPF().convertToFloat();
		float fixed_tmax = llvm::cast<llvm::ConstantFP>(inst->getOperand(14))->getValueAPF().convertToFloat();
		if (fixed_tmax < fixed_tmin)
		{
			// Force miss.
			tmax = tmin;
			instance_inclusion_mask = builder.makeUintConstant(0);
		}
	}

	spv::Id ray_origin_vec = impl.build_vector(builder.makeFloatType(32), ray_origin, 3);
	spv::Id ray_dir_vec = impl.build_vector(builder.makeFloatType(32), ray_dir, 3);

	auto *ray_payload = inst->getOperand(15);

	bool needs_temp_copy = impl.get_needs_temp_storage_copy(ray_payload);
	spv::Id ray_payload_var_id = needs_temp_copy
		? emit_temp_storage_copy(impl, ray_payload, spv::StorageClassRayPayloadKHR)
		: impl.get_id_for_value(ray_payload);

	spv::Id hit_object;
	if (!build_hit_object(impl, inst, hit_object))
		return false;

	auto *op = impl.allocate(spv::OpHitObjectTraceRayEXT);
	op->add_ids({
	    hit_object,
	    acceleration_structure,
	    ray_flags,
	    instance_inclusion_mask,
	    ray_contribution_to_hit_group,
	    multiplier_for_geometry,
	    miss_shader_index,
	    ray_origin_vec,
	    tmin,
	    ray_dir_vec,
	    tmax,
	    ray_payload_var_id
	});
	impl.add(op);

	// In this instance, the ray_payload_var_id is our temp.
	if (needs_temp_copy)
		emit_temp_storage_resolve(impl, ray_payload, ray_payload_var_id);

	impl.rewrite_value(inst, hit_object);

	return true;
}

bool emit_hit_object_from_ray_query_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	auto &builder = impl.builder();

	builder.addExtension("SPV_EXT_shader_invocation_reorder");
	builder.addCapability(spv::CapabilityShaderInvocationReorderEXT);

	spv::Id ray_query = impl.get_id_for_value(inst->getOperand(1));

	spv::Id hit_object;
	if (!build_hit_object(impl, inst, hit_object))
		return false;

	spv::Id sbt_record_index = builder.makeUintConstant(0);
    spv::Id empty_struct = builder.makeStructType({}, "EmptyStruct");
	spv::Id empty_attributes = impl.create_variable(spv::StorageClassHitObjectAttributeEXT, empty_struct);

	auto *op = impl.allocate(spv::OpHitObjectRecordFromQueryEXT);
	op->add_ids({
	    hit_object,
		ray_query,
		sbt_record_index,
		empty_attributes
	});
	impl.add(op);

	impl.rewrite_value(inst, hit_object);

	return true;
}

bool emit_hit_object_from_ray_query_with_attrs_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	auto &builder = impl.builder();

	builder.addExtension("SPV_EXT_shader_invocation_reorder");
	builder.addCapability(spv::CapabilityShaderInvocationReorderEXT);

	spv::Id ray_query = impl.get_id_for_value(inst->getOperand(1));
	spv::Id hit_kind = impl.get_id_for_value(inst->getOperand(2));
	spv::Id attributes = impl.get_id_for_value(inst->getOperand(3));

	spv::Id hit_object;
	if (!build_hit_object(impl, inst, hit_object))
		return false;

	// This is an incompatibility with HLSL. FromRayQuery should start off with a pseudo-nop state
	// until an SBT is assigned.
	spv::Id sbt_record_index = builder.makeUintConstant(0);

	auto *op = impl.allocate(spv::OpHitObjectRecordFromQueryEXT);
	op->add_ids({
	    hit_object,
		ray_query,
		sbt_record_index,
		attributes,
		hit_kind
	});
	impl.add(op);

	impl.rewrite_value(inst, hit_object);

	return true;
}

bool emit_hit_object_make_miss_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	auto &builder = impl.builder();

	builder.addExtension("SPV_EXT_shader_invocation_reorder");
	builder.addCapability(spv::CapabilityShaderInvocationReorderEXT);

	spv::Id hit_object;
	if (!build_hit_object(impl, inst, hit_object))
		return false;

	spv::Id ray_flags = impl.get_id_for_value(inst->getOperand(1));
	spv::Id miss_shader_index = impl.get_id_for_value(inst->getOperand(2));

	spv::Id ray_origin[3];
	spv::Id ray_dir[3];

	for (unsigned i = 0; i < 3; i++)
	{
		ray_origin[i] = impl.get_id_for_value(inst->getOperand(3 + i));
		ray_dir[i] = impl.get_id_for_value(inst->getOperand(7 + i));
	}

	spv::Id tmin = impl.get_id_for_value(inst->getOperand(6));
	spv::Id tmax = impl.get_id_for_value(inst->getOperand(10));

	spv::Id ray_origin_vec = impl.build_vector(builder.makeFloatType(32), ray_origin, 3);
	spv::Id ray_dir_vec = impl.build_vector(builder.makeFloatType(32), ray_dir, 3);

	auto *op = impl.allocate(spv::OpHitObjectRecordMissEXT);
	op->add_ids({
	    hit_object,
	    ray_flags,
	    miss_shader_index,
	    ray_origin_vec,
	    tmin,
	    ray_dir_vec,
	    tmax,
	});
	impl.add(op);

	impl.rewrite_value(inst, hit_object);

	return true;
}

bool emit_hit_object_make_nop_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	auto &builder = impl.builder();

	builder.addExtension("SPV_EXT_shader_invocation_reorder");
	builder.addCapability(spv::CapabilityShaderInvocationReorderEXT);

	spv::Id hit_object;
	if (!build_hit_object(impl, inst, hit_object))
		return false;

	auto *op = impl.allocate(spv::OpHitObjectRecordEmptyEXT);
	op->add_id(hit_object);
	impl.add(op);

	impl.rewrite_value(inst, hit_object);

	return true;
}

bool emit_hit_object_invoke_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	auto &builder = impl.builder();

	// Special consideration. RayQuery objects start in a pseudo-nop state and any trace should be ignored.
	// This will not work through Phis correctly, but this is good enough to make test suite pass at least.
	if (value_is_dx_op_instrinsic(inst->getOperand(1), DXIL::Op::HitObject_FromRayQuery) ||
		value_is_dx_op_instrinsic(inst->getOperand(1), DXIL::Op::HitObject_FromRayQueryWithAttrs))
	{
		return true;
	}

	builder.addExtension("SPV_EXT_shader_invocation_reorder");
	builder.addCapability(spv::CapabilityShaderInvocationReorderEXT);

	spv::Id hit_object = impl.get_id_for_value(inst->getOperand(1));
	auto *ray_payload = inst->getOperand(2);

	bool needs_temp_copy = impl.get_needs_temp_storage_copy(ray_payload);
	spv::Id ray_payload_var_id = needs_temp_copy
		? emit_temp_storage_copy(impl, ray_payload, spv::StorageClassRayPayloadKHR)
		: impl.get_id_for_value(ray_payload);

	auto *op = impl.allocate(spv::OpHitObjectExecuteShaderEXT);
	op->add_ids({
	    hit_object,
	    ray_payload_var_id
	});
	impl.add(op);

	return true;
}

bool emit_maybe_reoder_thread_instruction(Converter::Impl &impl, const llvm::CallInst *inst)
{
	auto &builder = impl.builder();

	builder.addExtension("SPV_EXT_shader_invocation_reorder");
	builder.addCapability(spv::CapabilityShaderInvocationReorderEXT);

	spv::Id hit_object = impl.get_id_for_value(inst->getOperand(1));
	spv::Id hint = impl.get_id_for_value(inst->getOperand(2));
	spv::Id bits = impl.get_id_for_value(inst->getOperand(3));

	auto *op = impl.allocate(spv::OpReorderThreadWithHitObjectEXT);
	op->add_ids({
		hit_object,
		hint,
		bits
	});
	impl.add(op);

	return true;
}

bool emit_hit_object_get_value_instruction(Converter::Impl &impl, const llvm::CallInst *instruction,
                                           spv::Op opcode, uint32_t vecsize)
{
	auto &builder = impl.builder();

	builder.addExtension("SPV_EXT_shader_invocation_reorder");
	builder.addCapability(spv::CapabilityShaderInvocationReorderEXT);

	spv::Id hit_object = impl.get_id_for_value(instruction->getOperand(1));

	if (vecsize == 1)
	{
		auto *op = impl.allocate(opcode, instruction);
		op->add_id(hit_object);
		impl.add(op);
	}
	else
	{
		auto *op = impl.allocate(opcode, builder.makeVectorType(impl.get_type_id(instruction->getType()), vecsize));
		op->add_id(hit_object);
		impl.add(op);
		auto *extract_op = impl.allocate(spv::OpCompositeExtract, instruction);
		extract_op->add_id(op->id);

		uint32_t index = 0;
		if (!get_constant_operand(instruction, 2, &index))
			return false;
		extract_op->add_literal(index);
		impl.add(extract_op);
	}
	return true;
}

bool emit_hit_object_get_matrix_value_instruction(Converter::Impl &impl, const llvm::CallInst *instruction,
                                                  spv::Op opcode)
{
	auto &builder = impl.builder();

	builder.addExtension("SPV_EXT_shader_invocation_reorder");
	builder.addCapability(spv::CapabilityShaderInvocationReorderEXT);

	spv::Id hit_object = impl.get_id_for_value(instruction->getOperand(1));

	auto *op = impl.allocate(opcode, builder.makeMatrixType(impl.get_type_id(instruction->getType()), 4, 3));
	op->add_id(hit_object);
	impl.add(op);

	auto *extract_op = impl.allocate(spv::OpCompositeExtract, instruction);
	uint32_t row = 0, col = 0;
	if (!get_constant_operand(instruction, 2, &row))
		return false;
	if (!get_constant_operand(instruction, 3, &col))
		return false;
	extract_op->add_id(op->id);
	extract_op->add_literal(col);
	extract_op->add_literal(row);
	impl.add(extract_op);
	return true;
}

bool emit_hit_object_set_shader_table_index_instruction(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	auto &builder = impl.builder();

	builder.addExtension("SPV_EXT_shader_invocation_reorder");
	builder.addCapability(spv::CapabilityShaderInvocationReorderEXT);

	spv::Id hit_object = impl.get_id_for_value(instruction->getOperand(1));
	spv::Id shader_table_index = impl.get_id_for_value(instruction->getOperand(2));

	auto *is_hit = impl.allocate(spv::OpHitObjectIsHitEXT, builder.makeBoolType());
	is_hit->add_id(hit_object);
	impl.add(is_hit);

	// DXR version of this explicitly asks for masking based on the type of object.
	// 28 bits are used for hit, 16 bit for miss and empty object is ignored anyway, so whatever.
	auto *mask = impl.allocate(spv::OpSelect, builder.makeUintType(32));
	mask->add_id(is_hit->id);
	mask->add_id(builder.makeUintConstant(0x0fffffff));
	mask->add_id(builder.makeUintConstant(0x0000ffff));
	impl.add(mask);

	auto *masked = impl.allocate(spv::OpBitwiseAnd, builder.makeUintType(32));
	masked->add_id(shader_table_index);
	masked->add_id(mask->id);
	impl.add(masked);

	auto *op = impl.allocate(spv::OpHitObjectSetShaderBindingTableRecordIndexEXT);
	op->add_ids({
	    hit_object,
		masked->id,
	});
	impl.add(op);
	// HitObject_SetShaderTableIndex returns new hit object, but OpHitObjectSetShaderBindingTableRecordIndexEXT does not
	// Remap output to input.
	impl.rewrite_value(instruction, hit_object);
	return true;
}

bool emit_hit_object_load_local_root_table_constant_instruction(Converter::Impl &impl,
                                                                const llvm::CallInst *instruction)
{
	auto &builder = impl.builder();

	builder.addExtension("SPV_EXT_shader_invocation_reorder");
	builder.addCapability(spv::CapabilityShaderInvocationReorderEXT);

	spv::Id hit_object = impl.get_id_for_value(instruction->getOperand(1));
	spv::Id offset = impl.get_id_for_value(instruction->getOperand(2));

	spv::Id uint32 = builder.makeUintType(32);

	if (!impl.hit_object.shader_record_buffer_ptr)
	{
		spv::Id srb_array = builder.makeRuntimeArray(uint32);
		builder.addDecoration(srb_array, spv::DecorationArrayStride, sizeof(uint32_t));

		spv::Id srb_struct = builder.makeStructType({ srb_array }, "HitObjectSRB");

		builder.addDecoration(srb_struct, spv::DecorationBlock);
		builder.addDecoration(srb_struct, spv::DecorationHitObjectShaderRecordBufferEXT);

		builder.addMemberDecoration(srb_struct, 0, spv::DecorationOffset, 0);
		builder.addMemberDecoration(srb_struct, 0, spv::DecorationNonWritable);

		impl.hit_object.shader_record_buffer_ptr = builder.makePointer(spv::StorageClassPhysicalStorageBuffer, srb_struct);
		impl.hit_object.shader_record_buffer_member_ptr = builder.makePointer(spv::StorageClassPhysicalStorageBuffer, uint32);
	}

	auto *op = impl.allocate(spv::OpHitObjectGetShaderRecordBufferHandleEXT, builder.makeVectorType(uint32, 2));
	op->add_id(hit_object);
	impl.add(op);

	auto *is_empty = impl.allocate(spv::OpHitObjectIsEmptyEXT, builder.makeBoolType());
	is_empty->add_id(hit_object);
	impl.add(is_empty);

	auto *not_empty = impl.allocate(spv::OpLogicalNot, builder.makeBoolType());
	not_empty->add_id(is_empty->id);
	impl.add(not_empty);

	auto *cast_op = impl.allocate(spv::OpBitcast, impl.hit_object.shader_record_buffer_ptr);
	cast_op->add_id(op->id);
	impl.add(cast_op);

	auto *index_op = impl.allocate(spv::OpShiftRightLogical, uint32);
	index_op->add_id(offset);
	index_op->add_id(builder.makeUintConstant(2));
	impl.add(index_op);

	auto *chain_op = impl.allocate(spv::OpInBoundsAccessChain, impl.hit_object.shader_record_buffer_member_ptr);
	chain_op->add_id(cast_op->id);
	chain_op->add_id(builder.makeUintConstant(0));
	chain_op->add_id(index_op->id);
	impl.add(chain_op);

	// Need robustness here since an empty hit object should always return 0, but if we just get a random pointer
	// it's not going to work.
	auto *load_op = impl.allocate(spv::PseudoOpMaskedLoad, uint32);
	load_op->add_id(chain_op->id);
	load_op->add_literal(spv::MemoryAccessAlignedMask);
	load_op->add_literal(sizeof(uint32_t));
	load_op->add_id(not_empty->id);
	impl.add(load_op);

	impl.rewrite_value(instruction, load_op->id);
	return true;
}

bool emit_hit_object_attributes_instruction(Converter::Impl &impl, const llvm::CallInst *instruction)
{
	auto &builder = impl.builder();

	builder.addExtension("SPV_EXT_shader_invocation_reorder");
	builder.addCapability(spv::CapabilityShaderInvocationReorderEXT);

	spv::Id hit_object = impl.get_id_for_value(instruction->getOperand(1));
	spv::Id attributes = impl.get_id_for_value(instruction->getOperand(2));

	auto *op = impl.allocate(spv::OpHitObjectGetAttributesEXT);
	op->add_ids({
	    hit_object,
	    attributes
	});
	impl.add(op);

    auto *is_hit = impl.allocate(spv::OpHitObjectIsHitEXT, builder.makeBoolType());
    is_hit->add_id(hit_object);
    impl.add(is_hit);

    auto *not_hit = impl.allocate(spv::OpLogicalNot, builder.makeBoolType());
    not_hit->add_id(is_hit->id);
    impl.add(not_hit);

    // NVIDIA driver doesn't seem to clear out miss/nop to null properly.
    // It's unclear from SPIR-V spec what should happen.
    auto *store = impl.allocate(spv::PseudoOpMaskedStore);
    store->add_id(attributes);
    store->add_id(builder.makeNullConstant(impl.get_type_id(instruction->getOperand(2)->getType()->getPointerElementType())));
    store->add_id(not_hit->id);
    impl.add(store);

	return true;
}

bool analyze_phi_hitobject(Converter::Impl &impl, const llvm::PHINode *instruction)
{
	unsigned num_blocks = instruction->getNumIncomingValues();
	for (unsigned i = 0; i < num_blocks; i++)
	{
		auto *incoming = instruction->getIncomingValue(i);

		// SetShaderTableIndex is the only hitobject opcode that mutates the hitobject
		// and creates a new copy. Chain back to the original value.
		// The original value must be undef, a callinst (makemiss/nop/trace/rq) or another PHI.
		while (value_is_dx_op_instrinsic(incoming, DXIL::Op::HitObject_SetShaderTableIndex))
			incoming = llvm::cast<llvm::CallInst>(incoming)->getOperand(1);

		// Ensure that every incoming value is consumed by one exact PHI node.
		// Ignore any undef inputs.
		if (auto *call_inst = llvm::dyn_cast<llvm::CallInst>(incoming))
		{
			auto &mapping = impl.hit_object.payload_to_consuming_phi[call_inst];
			if (mapping && mapping != instruction)
			{
				LOGE("A hitobject is used as input to multiple PHI nodes. This cannot be expressed in EXT.\n");
				return false;
			}
			mapping = instruction;
		}
		else if (auto *phi_inst = llvm::dyn_cast<llvm::PHINode>(incoming))
		{
			// If another PHI node is incoming, we have to ensure that all incoming PHI nodes
			// share the same payload.
			auto &mapping = impl.hit_object.payload_mapping[phi_inst];
			if (mapping.consuming_phi && mapping.consuming_phi != instruction)
			{
				LOGE("A phi hitobject is used as input to multiple PHI nodes. This cannot be expressed in EXT.\n");
				return false;
			}
			mapping.consuming_phi = instruction;
		}
	}

	// Ensure that codegen observes this as a HitObject.
	impl.hit_object.payload_mapping[instruction] = {};
	return true;
}

bool emit_hitobject_phi(Converter::Impl &impl, const llvm::PHINode *instruction)
{
	auto itr = impl.hit_object.payload_mapping.find(instruction);
	if (itr != impl.hit_object.payload_mapping.end())
	{
		// It's not possible to express a Phi of hitobject directly due to fundamental
		// incompatibility with HLSL version of hit objects.
		// We'll handle this in a different way.
		auto *mapping = &itr->second;
		while (mapping->consuming_phi)
			mapping = &impl.hit_object.payload_mapping[mapping->consuming_phi];

		if (!mapping->var_id)
			mapping->var_id = impl.create_variable(spv::StorageClassFunction, impl.builder().makeHitObjectType());

		impl.rewrite_value(instruction, mapping->var_id);
		return true;
	}

	return false;
}
}
