#include "Log.h"
#include "IRConverter.h"
#include "IrGenerator.h"
#include "OverloadResolution.h"
#include "FrontendContext.h"
#include "ConstExprEvalHelpers.h"
#include "InlineVector.h"

namespace {
// Compiler-owned target helper with a private register ABI, never a source
// declaration or a type lookup fallback. Its COFF symbol is object-local.
constexpr std::string_view kWindowsStackProbeSymbol = "$flashcpp_stack_probe";

const TypeInfo* constructorTargetTypeInfo(const ConstructorCallOp& call) {
	if (const TypeInfo* target = tryGetTypeInfo(call.target_type_index)) {
		return target;
	}
	return call.resolved_constructor != nullptr ? tryGetTypeInfo(call.resolved_constructor->owning_type_index()) : nullptr;
}

const StructMemberFunction* selectCoffSecondaryOverride(const StructTypeInfo& record, const StructMemberFunction& slot) {
	const auto& base_function = slot.function_decl.as<FunctionDeclarationNode>();
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const TypeId base_signature = tryImportCanonicalMemberFunctionSignature(table, slot, {}, {});
	for (const auto& candidate : record.member_functions) {
		if (candidate.getName() != slot.getName() || candidate.cv_qualifier != slot.cv_qualifier || candidate.ref_qualifier != slot.ref_qualifier) {
			continue;
		}
		const auto* const function = candidate.function_decl.get_if<FunctionDeclarationNode>();
		if (function == nullptr || function->is_static() || function->is_variadic() != base_function.is_variadic()) {
			continue;
		}
		const TypeId signature = tryImportCanonicalMemberFunctionSignature(table, candidate, {}, {});
		const bool matches = base_signature && signature ? table.functionParameters(base_signature) == table.functionParameters(signature) :
			ConstExpr::sameConstexprMemberParameterTypes(*function, base_function);
		if (matches) {
			return &candidate;
		}
	}
	return &slot;
}

struct CoffSecondaryTarget {
	const StructMemberFunction* member;
	int64_t adjustment;
};

CoffSecondaryTarget selectCoffSecondaryTarget(const StructTypeInfo& complete, const BaseClassSpecifier& base, const StructMemberFunction& slot) {
	const int64_t offset = static_cast<int64_t>(base.offset);
	if (const StructMemberFunction* direct = selectCoffSecondaryOverride(complete, slot); direct != &slot) {
		return {direct, offset};
	}
	if (!base.is_virtual) {
		return {&slot, 0};
	}

	struct Subobject {
		TypeIndex type;
		int64_t offset;
	};
	FlashCpp::InlineVector<Subobject, FlashCpp::InlineVectorSpillFamily::ClassLayout, 2> pending;
	auto enqueueBases = [&](const StructTypeInfo& record, int64_t parent_offset) {
		for (const BaseClassSpecifier& edge : record.base_classes) {
			if (edge.is_deferred || edge.type_index == base.type_index) {
				continue;
			}
			int64_t subobject_offset = parent_offset + static_cast<int64_t>(edge.offset);
			if (edge.is_virtual) {
				const auto placed = std::ranges::find(complete.virtual_bases, edge.type_index, &BaseClassSpecifier::type_index);
				if (placed == complete.virtual_bases.end()) {
					continue;
				}
				subobject_offset = static_cast<int64_t>(placed->offset);
				if (std::ranges::any_of(pending, [&](const Subobject& entry) { return entry.type == edge.type_index && entry.offset == subobject_offset; })) {
					continue;
				}
			}
			pending.push_back({edge.type_index, subobject_offset});
		}
	};
	enqueueBases(complete, 0);
	CoffSecondaryTarget target{&slot, 0};
	TypeIndex target_owner;
	for (size_t i = 0; i < pending.size(); ++i) {
		const Subobject current = pending[i];
		const StructTypeInfo* const record = tryGetStructTypeInfo(current.type);
		if (record == nullptr || std::ranges::find(record->virtual_bases, base.type_index, &BaseClassSpecifier::type_index) == record->virtual_bases.end()) {
			continue;
		}
		const StructMemberFunction* const candidate = selectCoffSecondaryOverride(*record, slot);
		if (candidate == &slot) {
			enqueueBases(*record, current.offset);
		} else if (!target_owner.is_valid() || tryFindPublishedDerivedBaseOffset(requireFrontendContext().canonicalTypes(), current.type, target_owner)) {
			target = {candidate, offset - current.offset};
			target_owner = current.type;
		}
	}
	return target;
}

uint32_t checkedStackFrameSize(uint64_t size_bytes) {
	if (size_bytes > INT_MAX) {
		throw InternalError("Function frame exceeds the target stack displacement range");
	}
	return static_cast<uint32_t>(size_bytes);
}

uint32_t codeViewTypeIndex(TypeCategory type_cat) {
	switch (type_cat) {
	case TypeCategory::Int:
		return 0x74;		 // T_INT4
	case TypeCategory::Float:
		return 0x40;	 // T_REAL32
	case TypeCategory::Double:
		return 0x41;	 // T_REAL64
	case TypeCategory::Char:
		return 0x10;	 // T_CHAR
	case TypeCategory::Bool:
		return 0x30;	 // T_BOOL08
	case TypeCategory::Struct:
		return 0x603;  // T_64PVOID for struct pointers / aggregate references
	default:
		return 0x74;					 // T_INT4 fallback
	}
}

uint64_t encodeFloatingImmediateBits(double value, int value_size_bits) {
	if (value_size_bits == 32) {
		float float_value = static_cast<float>(value);
		uint32_t float_bits = 0;
		std::memcpy(&float_bits, &float_value, sizeof(float_bits));
		return float_bits;
	}

	uint64_t bits = 0;
	std::memcpy(&bits, &value, sizeof(bits));
	return bits;
}
} // namespace

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::convert(const Ir& ir, const std::string_view filename, const std::string_view source_filename, bool show_timing) {

		// High-level timing (always enabled when show_timing=true)
	auto convert_start = std::chrono::high_resolution_clock::now();

		// Pre-allocate text section buffer based on IR instruction count.
		// Empirical worst case: ~33 bytes of machine code per IR instruction
		// (variadic functions with complex calling conventions).
		// Use 36 bytes/instr to guarantee no reallocations during codegen.
	const size_t ir_count = ir.getInstructions().size();
	constexpr size_t BYTES_PER_IR_INSTRUCTION = 36;
	textSectionData.reserve(ir_count * BYTES_PER_IR_INSTRUCTION);

		// Group instructions by function for stack space calculation
	{
		ProfilingTimer timer("Group instructions by function", show_timing);
		groupInstructionsByFunction(ir);
	}

		// Detailed profiling accumulators (only active when ENABLE_DETAILED_PROFILING is set)
#if ENABLE_DETAILED_PROFILING
	ProfilingAccumulator funcDecl_accum("FunctionDecl instructions");
	ProfilingAccumulator varDecl_accum("VariableDecl instructions");
	ProfilingAccumulator return_accum("Return instructions");
	ProfilingAccumulator funcCall_accum("FunctionCall instructions");
	ProfilingAccumulator arithmetic_accum("Arithmetic instructions");
	ProfilingAccumulator comparison_accum("Comparison instructions");
	ProfilingAccumulator control_flow_accum("Control flow instructions");
	ProfilingAccumulator memory_accum("Memory access instructions");
#endif

	auto ir_processing_start = std::chrono::high_resolution_clock::now();
	const auto& instructions = ir.getInstructions();
	// Convert IR-lowering failures into user-facing CompileError with function context.
	// Codegen errors abort the whole translation unit rather than emitting empty symbols.
	auto throwCodegenFailure = [&](const std::exception& e) -> void {
		StringBuilder sb;
		sb.append("Code generation failed"sv);
		if (current_function_name_.isValid()) {
			sb.append(" in function '"sv);
			sb.append(StringTable::getStringView(current_function_name_));
			sb.append("'"sv);
		}
		if (current_function_mangled_name_.isValid() &&
			current_function_mangled_name_ != current_function_name_) {
			sb.append(" ("sv);
			sb.append(StringTable::getStringView(current_function_mangled_name_));
			sb.append(")"sv);
		}
		sb.append(": "sv);
		sb.append(e.what());
		throw CompileError(std::string(sb.commit()));
	};
	for (size_t ir_idx = 0; ir_idx < instructions.size(); ++ir_idx) {
		const auto& instruction = instructions[ir_idx];

#if ENABLE_DETAILED_PROFILING
		auto instr_start = std::chrono::high_resolution_clock::now();
#endif

			// Add line mapping for debug information if line number is available
		if (instruction.getOpcode() != IrOpcode::FunctionDecl && instruction.getOpcode() != IrOpcode::Return && instruction.getLineNumber() > 0) {
			addLineMapping(instruction.getLineNumber());
		}

		try {
			switch (instruction.getOpcode()) {
			case IrOpcode::Unreachable:
				emitUnreachable(textSectionData);
				break;
			case IrOpcode::FunctionDecl:
				FLASH_LOG(Codegen, Debug, "Processing IrOpcode::FunctionDecl");
				handleFunctionDecl(instruction);
				break;
			case IrOpcode::VariableDecl:
				FLASH_LOG(Codegen, Debug, "Processing IrOpcode::VariableDecl");
				handleVariableDecl(instruction);
				break;
			case IrOpcode::InitLocalConstruction:
				handleInitLocalConstruction(instruction);
				break;
			case IrOpcode::MarkConstructed:
				handleMarkConstructed(instruction);
				break;
			case IrOpcode::Return:
				FLASH_LOG(Codegen, Debug, "Processing IrOpcode::Return");
				handleReturn(instruction);
				break;
			case IrOpcode::FunctionCall:
				FLASH_LOG(Codegen, Debug, "Processing IrOpcode::FunctionCall");
				handleFunctionCall(instruction);
				break;
			case IrOpcode::StackAlloc:
				handleStackAlloc(instruction);
				break;
			case IrOpcode::Add:
				handleAdd(instruction);
				break;
			case IrOpcode::Subtract:
				handleSubtract(instruction);
				break;
			case IrOpcode::Multiply:
				handleMultiply(instruction);
				break;
			case IrOpcode::Divide:
				handleDivide(instruction);
				break;
			case IrOpcode::UnsignedDivide:
				handleUnsignedDivide(instruction);
				break;
			case IrOpcode::ShiftLeft:
				handleShiftLeft(instruction);
				break;
			case IrOpcode::ShiftRight:
				handleShiftRight(instruction);
				break;
			case IrOpcode::UnsignedShiftRight:
				handleUnsignedShiftRight(instruction);
				break;
			case IrOpcode::BitwiseAnd:
				handleBitwiseAnd(instruction);
				break;
			case IrOpcode::BitwiseOr:
				handleBitwiseOr(instruction);
				break;
			case IrOpcode::BitwiseXor:
				handleBitwiseXor(instruction);
				break;
			case IrOpcode::Modulo:
				handleModulo(instruction);
				break;
			case IrOpcode::UnsignedModulo:
				handleUnsignedModulo(instruction);
				break;
			case IrOpcode::FloatAdd:
				handleFloatAdd(instruction);
				break;
			case IrOpcode::FloatSubtract:
				handleFloatSubtract(instruction);
				break;
			case IrOpcode::FloatMultiply:
				handleFloatMultiply(instruction);
				break;
			case IrOpcode::FloatDivide:
				handleFloatDivide(instruction);
				break;
			case IrOpcode::Equal:
				handleEqual(instruction);
				break;
			case IrOpcode::NotEqual:
				handleNotEqual(instruction);
				break;
			case IrOpcode::LessThan:
				handleLessThan(instruction);
				break;
			case IrOpcode::LessEqual:
				handleLessEqual(instruction);
				break;
			case IrOpcode::GreaterThan:
				handleGreaterThan(instruction);
				break;
			case IrOpcode::GreaterEqual:
				handleGreaterEqual(instruction);
				break;
			case IrOpcode::UnsignedLessThan:
				handleUnsignedLessThan(instruction);
				break;
			case IrOpcode::UnsignedLessEqual:
				handleUnsignedLessEqual(instruction);
				break;
			case IrOpcode::UnsignedGreaterThan:
				handleUnsignedGreaterThan(instruction);
				break;
			case IrOpcode::UnsignedGreaterEqual:
				handleUnsignedGreaterEqual(instruction);
				break;
			case IrOpcode::FloatEqual:
				handleFloatEqual(instruction);
				break;
			case IrOpcode::FloatNotEqual:
				handleFloatNotEqual(instruction);
				break;
			case IrOpcode::FloatLessThan:
				handleFloatLessThan(instruction);
				break;
			case IrOpcode::FloatLessEqual:
				handleFloatLessEqual(instruction);
				break;
			case IrOpcode::FloatGreaterThan:
				handleFloatGreaterThan(instruction);
				break;
			case IrOpcode::FloatGreaterEqual:
				handleFloatGreaterEqual(instruction);
				break;
			case IrOpcode::LogicalAnd:
				handleLogicalAnd(instruction);
				break;
			case IrOpcode::LogicalOr:
				handleLogicalOr(instruction);
				break;
			case IrOpcode::LogicalNot:
				handleLogicalNot(instruction);
				break;
			case IrOpcode::BitwiseNot:
				handleBitwiseNot(instruction);
				break;
			case IrOpcode::Negate:
				handleNegate(instruction);
				break;
			case IrOpcode::SignExtend:
				handleSignExtend(instruction);
				break;
			case IrOpcode::ZeroExtend:
				handleZeroExtend(instruction);
				break;
			case IrOpcode::Truncate:
				handleTruncate(instruction);
				break;
			case IrOpcode::FloatToInt:
				handleFloatToInt(instruction);
				break;
			case IrOpcode::IntToFloat:
				handleIntToFloat(instruction);
				break;
			case IrOpcode::FloatToFloat:
				handleFloatToFloat(instruction);
				break;
			case IrOpcode::AddAssign:
				handleAddAssign(instruction);
				break;
			case IrOpcode::SubAssign:
				handleSubAssign(instruction);
				break;
			case IrOpcode::MulAssign:
				handleMulAssign(instruction);
				break;
			case IrOpcode::DivAssign:
				handleDivAssign(instruction);
				break;
			case IrOpcode::ModAssign:
				handleModAssign(instruction);
				break;
			case IrOpcode::AndAssign:
				handleAndAssign(instruction);
				break;
			case IrOpcode::OrAssign:
				handleOrAssign(instruction);
				break;
			case IrOpcode::XorAssign:
				handleXorAssign(instruction);
				break;
			case IrOpcode::ShlAssign:
				handleShlAssign(instruction);
				break;
			case IrOpcode::ShrAssign:
				FLASH_LOG(Codegen, Debug, "Processing IrOpcode::ShrAssign");
				handleShrAssign(instruction);
				break;
			case IrOpcode::Assignment:
				FLASH_LOG(Codegen, Debug, "Processing IrOpcode::Assignment");
				handleAssignment(instruction);
				break;
			case IrOpcode::Label:
				handleLabel(instruction);
				break;
			case IrOpcode::Branch:
				handleBranch(instruction);
				break;
			case IrOpcode::ConditionalBranch:
				handleConditionalBranch(instruction);
				break;
			case IrOpcode::LoopBegin:
				handleLoopBegin(instruction);
				break;
			case IrOpcode::LoopEnd:
				handleLoopEnd(instruction);
				break;
			case IrOpcode::ScopeBegin:
				// No code generation needed - just a marker
				break;
			case IrOpcode::ScopeEnd:
				// No code generation needed - destructors are already emitted before this
				break;
			case IrOpcode::Break:
				handleBreak(instruction);
				break;
			case IrOpcode::Continue:
				handleContinue(instruction);
				break;
			case IrOpcode::ArrayAccess:
				handleArrayAccess(instruction);
				break;
			case IrOpcode::ArrayStore:
				handleArrayStore(instruction);
				break;
			case IrOpcode::ArrayElementAddress:
				handleArrayElementAddress(instruction);
				break;
			case IrOpcode::StringLiteral:
				handleStringLiteral(instruction);
				break;
			case IrOpcode::PreIncrement:
				handlePreIncrement(instruction);
				break;
			case IrOpcode::PostIncrement:
				handlePostIncrement(instruction);
				break;
			case IrOpcode::PreDecrement:
				handlePreDecrement(instruction);
				break;
			case IrOpcode::PostDecrement:
				handlePostDecrement(instruction);
				break;
			case IrOpcode::AddressOf:
				handleAddressOf(instruction);
				break;
			case IrOpcode::AddressOfMember:
				handleAddressOfMember(instruction);
				break;
			case IrOpcode::ComputeAddress:
				handleComputeAddress(instruction);
				break;
			case IrOpcode::VirtualBaseAdjust:
				handleVirtualBaseAdjust(instruction);
				break;
			case IrOpcode::Dereference:
				handleDereference(instruction);
				break;
			case IrOpcode::DereferenceStore:
				handleDereferenceStore(instruction);
				break;
			case IrOpcode::MemberAccess:
				handleMemberAccess(instruction);
				break;
			case IrOpcode::MemberStore:
				handleMemberStore(instruction);
				break;
			case IrOpcode::ConstructorCall:
				handleConstructorCall(instruction);
				break;
			case IrOpcode::DestructorCall:
				handleDestructorCall(instruction);
				break;
			case IrOpcode::VirtualCall:
				handleVirtualCall(instruction);
				break;
			case IrOpcode::HeapAlloc:
				handleHeapAlloc(instruction);
				break;
			case IrOpcode::HeapAllocArray:
				handleHeapAllocArray(instruction);
				break;
			case IrOpcode::HeapFree:
				handleHeapFree(instruction);
				break;
			case IrOpcode::PlacementNew:
				handlePlacementNew(instruction);
				break;
			case IrOpcode::Typeid:
				handleTypeid(instruction);
				break;
			case IrOpcode::DynamicCast:
				handleDynamicCast(instruction);
				break;
			case IrOpcode::GlobalVariableDecl:
				handleGlobalVariableDecl(instruction);
				break;
			case IrOpcode::GlobalLoad:
				handleGlobalLoad(instruction);
				break;
			case IrOpcode::GlobalStore:
				handleGlobalStore(instruction);
				break;
			case IrOpcode::FunctionAddress:
				handleFunctionAddress(instruction);
				break;
			case IrOpcode::IndirectCall:
				handleIndirectCall(instruction);
				break;
			case IrOpcode::TryBegin:
				handleTryBegin(instruction);
				break;
			case IrOpcode::TryEnd:
				handleTryEnd(instruction);
				break;
			case IrOpcode::CatchBegin:
				handleCatchBegin(instruction);
				break;
			case IrOpcode::CatchEnd:
				handleCatchEnd(instruction);
				break;
			case IrOpcode::Throw:
				handleThrow(instruction);
				break;
			case IrOpcode::Rethrow:
				handleRethrow(instruction);
				break;
			case IrOpcode::FunctionCleanupLP:
				handleFunctionCleanupLP(instruction);
				break;
			case IrOpcode::ElfCatchNoMatch:
				handleElfCatchNoMatch(instruction);
				break;
			// Windows SEH (Structured Exception Handling)
			case IrOpcode::SehTryBegin:
				handleSehTryBegin(instruction);
				break;
			case IrOpcode::SehTryEnd:
				handleSehTryEnd(instruction);
				break;
			case IrOpcode::SehExceptBegin:
				handleSehExceptBegin(instruction);
				break;
			case IrOpcode::SehExceptEnd:
				handleSehExceptEnd(instruction);
				break;
			case IrOpcode::SehFinallyBegin:
				handleSehFinallyBegin(instruction);
				break;
			case IrOpcode::SehFinallyEnd:
				handleSehFinallyEnd(instruction);
				break;
			case IrOpcode::SehFinallyCall:
				handleSehFinallyCall(instruction);
				break;
			case IrOpcode::SehFilterBegin:
				handleSehFilterBegin(instruction);
				break;
			case IrOpcode::SehFilterEnd:
				handleSehFilterEnd(instruction);
				break;
			case IrOpcode::SehLeave:
				handleSehLeave(instruction);
				break;
			case IrOpcode::SehGetExceptionCode:
				handleSehGetExceptionCode(instruction);
				break;
			case IrOpcode::SehGetExceptionInfo:
				handleSehGetExceptionInfo(instruction);
				break;
			case IrOpcode::SehSaveExceptionCode:
				handleSehSaveExceptionCode(instruction);
				break;
			case IrOpcode::SehGetExceptionCodeBody:
				handleSehGetExceptionCodeBody(instruction);
				break;
			case IrOpcode::SehAbnormalTermination:
				handleSehAbnormalTermination(instruction);
				break;
			default:
				throw InternalError("Not implemented yet");
				break;
			}
		} catch (const CompileError&) {
			// Semantic errors must propagate — they are real compilation failures.
			throw;
		} catch (const InternalError& e) {
			// Fail compilation with function context instead of emitting an empty symbol.
			throwCodegenFailure(e);
		} catch (const std::exception& e) {
			// Same treatment for unexpected codegen failures.
			throwCodegenFailure(e);
		}

#if ENABLE_DETAILED_PROFILING
		auto instr_end = std::chrono::high_resolution_clock::now();
		auto instr_duration = std::chrono::duration_cast<std::chrono::microseconds>(instr_end - instr_start);

			// Categorize and accumulate timing
		switch (instruction.getOpcode()) {
		case IrOpcode::FunctionDecl:
			funcDecl_accum.add(instr_duration);
			break;
		case IrOpcode::VariableDecl:
		case IrOpcode::StackAlloc:
			varDecl_accum.add(instr_duration);
			break;
		case IrOpcode::Return:
			return_accum.add(instr_duration);
			break;
		case IrOpcode::FunctionCall:
			funcCall_accum.add(instr_duration);
			break;
		case IrOpcode::Add:
		case IrOpcode::Subtract:
		case IrOpcode::Multiply:
		case IrOpcode::Divide:
		case IrOpcode::UnsignedDivide:
		case IrOpcode::Modulo:
		case IrOpcode::UnsignedModulo:
		case IrOpcode::FloatAdd:
		case IrOpcode::FloatSubtract:
		case IrOpcode::FloatMultiply:
		case IrOpcode::FloatDivide:
		case IrOpcode::ShiftLeft:
		case IrOpcode::ShiftRight:
		case IrOpcode::UnsignedShiftRight:
		case IrOpcode::BitwiseAnd:
		case IrOpcode::BitwiseOr:
		case IrOpcode::BitwiseXor:
		case IrOpcode::BitwiseNot:
		case IrOpcode::LogicalNot:
		case IrOpcode::Negate:
		case IrOpcode::PreIncrement:
		case IrOpcode::PostIncrement:
		case IrOpcode::PreDecrement:
		case IrOpcode::PostDecrement:
			arithmetic_accum.add(instr_duration);
			break;
		case IrOpcode::Equal:
		case IrOpcode::NotEqual:
		case IrOpcode::LessThan:
		case IrOpcode::LessEqual:
		case IrOpcode::GreaterThan:
		case IrOpcode::GreaterEqual:
		case IrOpcode::UnsignedLessThan:
		case IrOpcode::UnsignedLessEqual:
		case IrOpcode::UnsignedGreaterThan:
		case IrOpcode::UnsignedGreaterEqual:
		case IrOpcode::FloatEqual:
		case IrOpcode::FloatNotEqual:
		case IrOpcode::FloatLessThan:
		case IrOpcode::FloatLessEqual:
		case IrOpcode::FloatGreaterThan:
		case IrOpcode::FloatGreaterEqual:
			comparison_accum.add(instr_duration);
			break;
		case IrOpcode::Label:
		case IrOpcode::Jump:
		case IrOpcode::JumpIfZero:
		case IrOpcode::JumpIfNotZero:
			control_flow_accum.add(instr_duration);
			break;
		case IrOpcode::AddressOf:
		case IrOpcode::Dereference:
		case IrOpcode::MemberAccess:
		case IrOpcode::MemberStore:
		case IrOpcode::ArrayAccess:
			memory_accum.add(instr_duration);
			break;
		case IrOpcode::ConstructorCall:
		case IrOpcode::DestructorCall:
			funcCall_accum.add(instr_duration);
			break;
		default:
			break;
		}
#endif // ENABLE_DETAILED_PROFILING
	}

	auto ir_processing_end = std::chrono::high_resolution_clock::now();

	if (show_timing) {
		auto ir_duration = std::chrono::duration_cast<std::chrono::microseconds>(ir_processing_end - ir_processing_start);
		printf("    IR instruction processing: %8.3f ms\n", ir_duration.count() / 1000.0);
		printf("    Text section: %zu bytes generated, %zu reserved (%.1f%% utilization, %zu IR instructions, %.1f bytes/instr)\n",
			   textSectionData.size(), textSectionData.capacity(),
			   textSectionData.capacity() > 0 ? (100.0 * textSectionData.size() / textSectionData.capacity()) : 0.0,
			   ir_count,
			   ir_count > 0 ? (double)textSectionData.size() / ir_count : 0.0);
		if (textSectionData.size() > ir_count * BYTES_PER_IR_INSTRUCTION) {
			printf("    WARNING: textSectionData exceeded reserve! Consider increasing BYTES_PER_IR_INSTRUCTION (currently %zu)\n",
				   BYTES_PER_IR_INSTRUCTION);
		}
	}

#if ENABLE_DETAILED_PROFILING
	printf("\n  Detailed instruction timing:\n");
	funcDecl_accum.print();
	varDecl_accum.print();
	return_accum.print();
	funcCall_accum.print();
	arithmetic_accum.print();
	comparison_accum.print();
	control_flow_accum.print();
	memory_accum.print();
	printf("\n");
#endif

		// Use the provided source filename, or fall back to a default if not provided
	std::string actual_source_file = source_filename.empty() ? "test_debug.cpp" : std::string(source_filename);
	{
		ProfilingTimer timer("Add source file", show_timing);
		writer.add_source_file(actual_source_file);
	}

	{
		ProfilingTimer timer("Finalize sections", show_timing);
		finalizeSections();
	}

		// Clean up the last function's variable scope AFTER finalizeSections has used it
		// for stack size patching
	if (!variable_scopes.empty()) {
		variable_scopes.pop_back();
	}

	{
		ProfilingTimer timer("Write object file", show_timing);
		uint64_t ir_used_bytes = textSectionData.size();
		uint64_t ir_reserved_bytes = textSectionData.capacity();
		for (const GlobalVariableInfo& global : global_variables_) {
			ir_used_bytes += global.init_data.size();
			ir_reserved_bytes += global.init_data.capacity();
		}
		requireFrontendContext().recordIrDomainStats(ir_used_bytes, ir_reserved_bytes);
		writer.write(std::string(filename));
	}

	if (show_timing) {
		auto convert_end = std::chrono::high_resolution_clock::now();
		auto total_duration = std::chrono::duration_cast<std::chrono::microseconds>(convert_end - convert_start);
		printf("    Total code generation:     %8.3f ms\n", total_duration.count() / 1000.0);
	}
}

template <class TWriterClass>
std::pair<std::vector<ObjectFileWriter::TryBlockInfo>, std::vector<ObjectFileWriter::UnwindMapEntryInfo>> IrToObjConverter<TWriterClass>::convertExceptionInfoToWriterFormat() {
	std::vector<ObjectFileWriter::TryBlockInfo> try_blocks;
	for (const auto& try_block : current_function_try_blocks_) {
		ObjectFileWriter::TryBlockInfo block_info;
		block_info.try_start_offset = try_block.try_start_offset;
		block_info.try_end_offset = try_block.try_end_offset;
		for (const auto& handler : try_block.catch_handlers) {
			ObjectFileWriter::CatchHandlerInfo handler_info;
			handler_info.type_index = static_cast<uint32_t>(handler.type_index.index());
			handler_info.handler_offset = handler.handler_offset;
			handler_info.handler_end_offset = handler.handler_end_offset;
			handler_info.funclet_entry_offset = handler.funclet_entry_offset;
			handler_info.funclet_end_offset = handler.funclet_end_offset;
			handler_info.is_catch_all = handler.is_catch_all;
			handler_info.is_const = handler.is_const;
			handler_info.is_reference = handler.is_reference();
			handler_info.is_rvalue_reference = handler.is_rvalue_reference();

				// Use pre-computed frame offset for caught exception object
			handler_info.catch_obj_offset = handler.catch_obj_stack_offset;

				// Get type name for type descriptor generation
			if (!handler.is_catch_all) {
					// Use IrType to detect struct-like types (both Type::Struct and Type::UserDefined
					// map to IrType::Struct) and distinguish them from primitive built-in types.
				IrType exc_ir_type = toIrType(handler.type_index.category());
				if (exc_ir_type != IrType::Void && !isIrStructType(exc_ir_type)) {
						// Built-in type - get name from TypeCategory
					handler_info.type_name = getTypeName(handler.type_index.category());
				} else if (const TypeInfo* ti = tryGetTypeInfo(handler.type_index)) {
						// User-defined type - get name from gTypeInfo
					handler_info.type_name = StringTable::getStringView(ti->name());
				}
			}

			block_info.catch_handlers.push_back(handler_info);
		}
		try_blocks.push_back(block_info);
	}

	std::vector<ObjectFileWriter::UnwindMapEntryInfo> unwind_map;
	for (const auto& unwind_entry : current_function_unwind_map_) {
		ObjectFileWriter::UnwindMapEntryInfo entry_info;
		entry_info.to_state = unwind_entry.to_state;
		entry_info.action = unwind_entry.action.isValid() ? std::string(StringTable::getStringView(unwind_entry.action)) : std::string();
		unwind_map.push_back(entry_info);
	}

	return {std::move(try_blocks), std::move(unwind_map)};
}

template <class TWriterClass>
std::vector<ObjectFileWriter::SehTryBlockInfo> IrToObjConverter<TWriterClass>::convertSehInfoToWriterFormat() {
	std::vector<ObjectFileWriter::SehTryBlockInfo> seh_try_blocks;

	for (const auto& seh_try_block : current_function_seh_try_blocks_) {
		ObjectFileWriter::SehTryBlockInfo block_info;
		block_info.try_start_offset = seh_try_block.try_start_offset;
		block_info.try_end_offset = seh_try_block.try_end_offset;

			// Check if this try block has an __except handler
		if (seh_try_block.except_handler.has_value()) {
			block_info.has_except_handler = true;
			block_info.except_handler.handler_offset = seh_try_block.except_handler->handler_offset;
			block_info.except_handler.filter_result = seh_try_block.except_handler->filter_result;
			block_info.except_handler.is_constant_filter = seh_try_block.except_handler->is_constant_filter;
			block_info.except_handler.constant_filter_value = seh_try_block.except_handler->constant_filter_value;
			block_info.except_handler.filter_funclet_offset = seh_try_block.except_handler->filter_funclet_offset;
		} else {
			block_info.has_except_handler = false;
		}

			// Check if this try block has a __finally handler
		if (seh_try_block.finally_handler.has_value()) {
			block_info.has_finally_handler = true;
			block_info.finally_handler.handler_offset = seh_try_block.finally_handler->handler_offset;
		} else {
			block_info.has_finally_handler = false;
		}

		seh_try_blocks.push_back(block_info);
	}

		// Reverse order: innermost scope entries must come first in the scope table
		// __C_specific_handler walks entries linearly and for nested __try blocks,
		// inner handlers (__finally) must be processed before outer handlers (__except)
	std::reverse(seh_try_blocks.begin(), seh_try_blocks.end());

	return seh_try_blocks;
}

template <class TWriterClass>
typename IrToObjConverter<TWriterClass>::RegToRegEncoding IrToObjConverter<TWriterClass>::encodeRegToRegInstruction(X64Register reg_field, X64Register rm_field, bool include_rex_w) {
	RegToRegEncoding result;

		// Determine if we need REX prefix
	bool needs_rex = include_rex_w; // Always need REX for 64-bit (REX.W)

		// Start with appropriate REX prefix
	result.rex_prefix = include_rex_w ? 0x48 : 0x40; // REX.W for 64-bit, base REX for 32-bit

		// Set REX.R if reg_field (source in Reg field of ModR/M) is R8-R15
	if (static_cast<uint8_t>(reg_field) >= 8) {
		result.rex_prefix |= 0x04; // Set REX.R bit
		needs_rex = true;
	}

		// Set REX.B if rm_field (destination in R/M field of ModR/M) is R8-R15
	if (static_cast<uint8_t>(rm_field) >= 8) {
		result.rex_prefix |= 0x01; // Set REX.B bit
		needs_rex = true;
	}

		// If we don't need REX prefix (32-bit op with registers < 8), set to 0
		// The caller should check if rex_prefix is 0 and skip emitting it
	if (!needs_rex) {
		result.rex_prefix = 0;
	}

		// Build ModR/M byte: Mod=11 (register-to-register), Reg=reg_field[2:0], R/M=rm_field[2:0]
	result.modrm_byte = 0xC0 +
						((static_cast<uint8_t>(reg_field) & 0x07) << 3) +
						(static_cast<uint8_t>(rm_field) & 0x07);

	return result;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitOpcodeExtInstruction(uint8_t opcode, typename IrToObjConverter<TWriterClass>::X64OpcodeExtension opcode_ext, X64Register rm_field, int size_in_bits) {
		// Determine if we need REX.W based on operand size
	uint8_t rex_prefix = (size_in_bits == 64) ? 0x48 : 0x40;

		// Check if rm_field needs REX.B (registers R8-R15)
	if (static_cast<uint8_t>(rm_field) >= 8) {
		rex_prefix |= 0x01; // Set REX.B
	}

		// Build ModR/M byte: 11 (register mode) + opcode extension in reg field + rm bits
	uint8_t ext_value = static_cast<uint8_t>(opcode_ext);
	uint8_t modrm_byte = 0xC0 | ((ext_value & 0x07) << 3) | (static_cast<uint8_t>(rm_field) & 0x07);

		// Emit the instruction
	textSectionData.push_back(rex_prefix);
	textSectionData.push_back(opcode);
	textSectionData.push_back(modrm_byte);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitBinaryOpInstruction(uint8_t opcode, X64Register src_reg, X64Register dst_reg, int size_in_bits) {
		// Determine if we need a REX prefix
	bool needs_rex = (size_in_bits == 64);  // Always need REX for 64-bit (REX.W)
	uint8_t rex_prefix = (size_in_bits == 64) ? 0x48 : 0x40;	 // REX.W for 64-bit, base REX for 32-bit

		// Check if registers need REX extensions
	if (static_cast<uint8_t>(src_reg) >= 8) {
		rex_prefix |= 0x04; // Set REX.R for source (reg field)
		needs_rex = true;
	}
	if (static_cast<uint8_t>(dst_reg) >= 8) {
		rex_prefix |= 0x01; // Set REX.B for destination (rm field)
		needs_rex = true;
	}

		// Build ModR/M byte: 11 (register mode) + src in reg field + dst in rm field
	uint8_t modrm_byte = 0xC0 | ((static_cast<uint8_t>(src_reg) & 0x07) << 3) | (static_cast<uint8_t>(dst_reg) & 0x07);

		// Emit the instruction
	if (needs_rex) {
		textSectionData.push_back(rex_prefix);
	}
	textSectionData.push_back(opcode);
	textSectionData.push_back(modrm_byte);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovRegToReg(X64Register src_reg, X64Register dst_reg, int src_size_in_bits) {
	emitBinaryOpInstruction(0x89, src_reg, dst_reg, src_size_in_bits);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitComparisonInstruction(const typename IrToObjConverter<TWriterClass>::ArithmeticOperationContext& ctx, uint8_t setcc_opcode) {
		// Compare operands: CMP dst, src (opcode 0x39)
		// Use the operand size to determine whether to use 32-bit or 64-bit operation
	emitBinaryOpInstruction(0x39, ctx.rhs_physical_reg, ctx.result_physical_reg, ctx.operand_size_in_bits);

		// Set result based on condition: setcc r8
		// IMPORTANT: Always use REX prefix (at least 0x40) for byte operations
		// Without REX, registers 4-7 map to AH, CH, DH, BH (high bytes)
		// With REX, registers 4-7 map to SPL, BPL, SIL, DIL (low bytes)
		// For registers 8-15, we need REX.B (0x41)
	uint8_t setcc_rex = (static_cast<uint8_t>(ctx.result_physical_reg) >= 8) ? 0x41 : 0x40;
	textSectionData.push_back(setcc_rex);
	std::array<uint8_t, 3> setccInst = {0x0F, setcc_opcode, static_cast<uint8_t>(0xC0 + (static_cast<uint8_t>(ctx.result_physical_reg) & 0x07))};
	textSectionData.insert(textSectionData.end(), setccInst.begin(), setccInst.end());

	// Zero-extend the low byte to full register: movzx r32, r8
	// include_rex_w=true ensures a REX prefix is always emitted, which is required
	// because the 4-byte emit pattern below unconditionally includes rex_prefix.
	auto movzx_encoding = encodeRegToRegInstruction(ctx.result_physical_reg, ctx.result_physical_reg, /* include_rex_w = */ true);
	std::array<uint8_t, 4> movzxInst = {movzx_encoding.rex_prefix, 0x0F, 0xB6, movzx_encoding.modrm_byte};
	textSectionData.insert(textSectionData.end(), movzxInst.begin(), movzxInst.end());

		// Store the result to the appropriate destination
	storeArithmeticResult(ctx);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitFloatComparisonInstruction(typename IrToObjConverter<TWriterClass>::ArithmeticOperationContext& ctx, uint8_t setcc_opcode) {
		// Use SSE comiss/comisd for comparison
		// Properly handles XMM8-XMM15 registers with REX prefix
	if (ctx.operand_type == TypeCategory::Float) {
			// comiss xmm1, xmm2 ([REX] 0F 2F /r)
		auto inst = generateSSEInstructionNoPrefix(0x0F, 0x2F, ctx.result_physical_reg, ctx.rhs_physical_reg);
		textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
	} else if (ctx.operand_type == TypeCategory::Double) {
			// comisd xmm1, xmm2 (66 [REX] 0F 2F /r)
		auto inst = generateSSEInstructionDouble(0x0F, 0x2F, ctx.result_physical_reg, ctx.rhs_physical_reg);
		textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
	}

		// Allocate a general-purpose register for the boolean result
	X64Register bool_reg = allocateRegisterWithSpilling();

		// Set result based on condition flags: SETcc r8
		// IMPORTANT: Always use REX prefix for byte operations to avoid high-byte registers
	uint8_t setcc_rex = (static_cast<uint8_t>(bool_reg) >= 8) ? REX_B : REX_BASE;
	textSectionData.push_back(setcc_rex);
	std::array<uint8_t, 3> setccInst = {0x0F, setcc_opcode, static_cast<uint8_t>(0xC0 | (static_cast<uint8_t>(bool_reg) & 0x07))};
	textSectionData.insert(textSectionData.end(), setccInst.begin(), setccInst.end());

		// Update context for boolean result (1 byte)
	ctx.result_value.setType(TypeCategory::Bool);
	ctx.result_value.size_in_bits = SizeInBits{8};
	ctx.result_physical_reg = bool_reg;

		// Store the result to the appropriate destination
	storeArithmeticResult(ctx);
}

template <class TWriterClass>
X64Register IrToObjConverter<TWriterClass>::loadGlobalVariable(StringHandle var_handle, std::string_view var_name,
															   TypeCategory operand_type, int operand_size_in_bits,
															   std::optional<X64Register> exclude_reg) {
	FLASH_LOG(Codegen, Debug, "StringHandle not found in local vars: '", var_name, "', checking global variables");

	const GlobalVariableInfo* global_info = nullptr;
	std::vector<const GlobalVariableInfo*> suffix_matches;

	for (const auto& global : global_variables_) {
		std::string_view global_name = StringTable::getStringView(global.name);

			// Match either exact name or qualified name ending with ::member_name
			// This handles cases like "value" matching "int_constant<-5>::value"
		if (global.name == var_handle) {
			global_info = &global;
			break;
		}

			// Check if global name ends with "::" + var_name using StringBuilder
		StringBuilder suffix_builder;
		suffix_builder.append("::"sv).append(var_name);
		std::string_view suffix = suffix_builder.preview();

		if (global_name.size() > suffix.size() &&
			global_name.substr(global_name.size() - suffix.size()) == suffix) {
			suffix_matches.push_back(&global);
			FLASH_LOG(Codegen, Debug, "  Potential suffix match: '", global_name, "' ends with '", suffix, "'");
		}

		suffix_builder.reset();
	}

		// If no exact match but exactly one suffix match, use it
	if (!global_info && suffix_matches.size() == 1) {
		global_info = suffix_matches[0];
		FLASH_LOG(Codegen, Debug, "  Using unique suffix match: '", StringTable::getStringView(global_info->name), "'");
	} else if (!global_info && suffix_matches.size() > 1) {
		FLASH_LOG(Codegen, Warning, "  Ambiguous: ", suffix_matches.size(), " globals match suffix '", var_name, "'");

			// Try to disambiguate by preferring the shortest qualified name (most specific match)
			// This heuristic assumes that the most specific match (e.g., "Foo::value" over "ns::Foo::value")
			// is more likely to be the intended target in the current context
		const GlobalVariableInfo* best_match = suffix_matches[0];
		size_t shortest_length = StringTable::getStringView(best_match->name).size();

		for (const auto* candidate : suffix_matches) {
			size_t candidate_length = StringTable::getStringView(candidate->name).size();
			if (candidate_length < shortest_length) {
				best_match = candidate;
				shortest_length = candidate_length;
			}
		}

		global_info = best_match;
		FLASH_LOG(Codegen, Debug, "  Disambiguated to shortest match: '", StringTable::getStringView(global_info->name), "'");
	}

	StringHandle reloc_name;
	if (!global_info) {
		FLASH_LOG(Codegen, Debug, "Global variable not in local storage, treating as external reference: '", var_name, "'");
		reloc_name = var_handle;
	} else {
		FLASH_LOG(Codegen, Debug, "Found global variable: '", StringTable::getStringView(global_info->name), "'");
		reloc_name = global_info->name;
	}

	X64Register result_reg;

		// Handle floating-point vs integer/pointer types
	if (is_floating_point_type(operand_type)) {
			// For float/double, allocate an XMM register
		result_reg = allocateXMMRegisterWithSpilling();
		bool is_float = (operand_type == TypeCategory::Float);
		uint32_t reloc_offset = emitFloatMovRipRelative(result_reg, is_float);

			// Add pending relocation for this global variable reference
		pending_global_relocations_.push_back({reloc_offset, reloc_name, IMAGE_REL_AMD64_REL32});
	} else {
			// For integers/pointers, allocate a general-purpose register
		if (exclude_reg.has_value()) {
			result_reg = allocateRegisterWithSpilling(exclude_reg.value());
		} else {
			result_reg = allocateRegisterWithSpilling();
		}

			// Emit MOV instruction with RIP-relative addressing
		uint32_t reloc_offset = emitMovRipRelative(result_reg, operand_size_in_bits);

			// Add pending relocation for this global variable reference
		pending_global_relocations_.push_back({reloc_offset, reloc_name, IMAGE_REL_AMD64_REL32});

		regAlloc.flushSingleDirtyRegister(result_reg);
	}

	return result_reg;
}

template <class TWriterClass>
typename IrToObjConverter<TWriterClass>::ArithmeticOperationContext IrToObjConverter<TWriterClass>::setupAndLoadArithmeticOperation(const IrInstruction& instruction, const char* operation_name) {
	const BinaryOp& bin_op = *getTypedPayload<BinaryOp>(instruction);

		// Determine result type based on operation
		// For comparisons, result is bool (8 bits for code generation)
		// For arithmetic operations, result type matches operand type
	TypeCategory result_type = bin_op.lhs.typeEnum();
	int result_size = bin_op.lhs.size_in_bits.value;

	auto opcode = instruction.getOpcode();
	bool is_comparison = (opcode == IrOpcode::Equal || opcode == IrOpcode::NotEqual ||
						  opcode == IrOpcode::LessThan || opcode == IrOpcode::LessEqual ||
						  opcode == IrOpcode::GreaterThan || opcode == IrOpcode::GreaterEqual ||
						  opcode == IrOpcode::UnsignedLessThan || opcode == IrOpcode::UnsignedLessEqual ||
						  opcode == IrOpcode::UnsignedGreaterThan || opcode == IrOpcode::UnsignedGreaterEqual ||
						  opcode == IrOpcode::FloatEqual || opcode == IrOpcode::FloatNotEqual ||
						  opcode == IrOpcode::FloatLessThan || opcode == IrOpcode::FloatLessEqual ||
						  opcode == IrOpcode::FloatGreaterThan || opcode == IrOpcode::FloatGreaterEqual);

		// Store the operand type and size for register allocation and loading decisions
	TypeCategory operand_type = bin_op.lhs.typeEnum();
	int operand_size = bin_op.lhs.size_in_bits.value;

	if (is_comparison) {
		result_type = TypeCategory::Bool;
		result_size = 8;	 // We store bool as 8 bits for register operations
	}

		// Create context with correct result type
	ArithmeticOperationContext ctx = {
		.result_value = makeTypedValue(result_type, SizeInBits{static_cast<int>(result_size)}, bin_op.result),
		.result_physical_reg = X64Register::Count,
		.rhs_physical_reg = X64Register::RCX,
		.operand_type = operand_type,
		.operand_size_in_bits = operand_size};
		// Propagate signedness so downstream consumers don't need to query via ctx.result_value.is_signed.
		// This is Phase 4 prep: once .type is removed, is_signed will be the only signedness source.
	ctx.result_value.is_signed = isSignedType(result_type);

		// Use IrType for runtime representation dispatch instead of branching on
		// semantic Type::Enum / Type::UserDefined.  effectiveIrType() computes the
		// correct IrType from the semantic type when ir_type hasn't been set yet
		// (transition period: not all TypedValue construction sites populate ir_type).
	IrType operand_ir_type = bin_op.lhs.effectiveIrType();

	if (operand_ir_type == IrType::Integer) {
			// IrType::Integer covers all integer-like types including enums.
			// If the semantic type is not recognized by is_integer_type()
			// (e.g. Type::Enum), coerce to a concrete integer type matching
			// the IR size so downstream register allocation picks the right width.
			// This coercion will become unnecessary once ArithmeticOperationContext
			// uses IrType instead of Type for operand_type (Phase 3).
		if (!is_integer_type(operand_type)) {
			TypeCategory int_type = (ctx.operand_size_in_bits <= 32) ? TypeCategory::Int : TypeCategory::UnsignedLongLong;
			if (!is_comparison) {
				ctx.result_value.setType(int_type);
				ctx.result_value.size_in_bits = SizeInBits{ctx.operand_size_in_bits};
			}
			ctx.operand_type = int_type;
		}
	} else if (operand_ir_type == IrType::Struct || isIrPointerLikeType(operand_ir_type) ||
			   operand_ir_type == IrType::Void) {
			// Pointer-like and struct types: force 64-bit integer semantics
			// for pointer offset calculations
		if (!is_comparison) {
			ctx.result_value.setType(TypeCategory::UnsignedLongLong);
			ctx.result_value.size_in_bits = SizeInBits{64};
		}
		ctx.operand_type = TypeCategory::UnsignedLongLong;
		ctx.operand_size_in_bits = 64;
	}
	// Operand loads below must follow the coerced runtime representation, not
	// the original semantic base type. This matters for pointer-like values
	// whose semantic category may be Float/Double but whose IR representation is
	// still a 64-bit address.
	operand_type = ctx.operand_type;
	operand_size = ctx.operand_size_in_bits;
	if (!isIrIntegerType(ctx.result_value.effectiveIrType()) && !isIrFloatingPointType(ctx.result_value.effectiveIrType())) {
		auto type_name = getTypeName(ctx.result_value.typeEnum());
		std::string type_desc = type_name.empty() ? std::string("type_id=") + std::to_string(static_cast<int>(ctx.result_value.typeEnum())) : std::string(type_name);
		throw InternalError(std::string("Only integer/boolean/floating-point/pointer-like ") + operation_name + " is supported, got " + type_desc);
	}

	ctx.result_physical_reg = X64Register::Count;
	if (std::holds_alternative<StringHandle>(bin_op.lhs.value) || std::holds_alternative<LocalVarId>(bin_op.lhs.value)) {
		const VariableKey lhs_key = variableKeyOf(bin_op.lhs.value).value();
		const VariableInfo* lhs_var_info = findVariableInfo(lhs_key);
		if (lhs_var_info != nullptr) {
			if (auto var_reg = regAlloc.tryGetStackVariableRegister(lhs_var_info->offset); var_reg.has_value()) {
				ctx.result_physical_reg = var_reg.value(); // value is already in a register, we can use it without a move!
			} else {
				assert(variable_scopes.back().scope_stack_space <= lhs_var_info->offset);

				if (is_floating_point_type(operand_type)) {
						// For float/double, allocate an XMM register
					ctx.result_physical_reg = allocateXMMRegisterWithSpilling();
					bool is_float = (operand_type == TypeCategory::Float);
					emitFloatMovFromFrame(ctx.result_physical_reg, lhs_var_info->offset, is_float);
				} else {
						// Check if this is a reference - if so, we need to dereference it
					auto ref_info = getIndirectStackInfo(lhs_var_info->offset);
					if (ref_info.has_value() && shouldImplicitlyDeref(ref_info.value())) {
							// This is a reference - load the pointer first, then dereference
						ctx.result_physical_reg = allocateRegisterWithSpilling();
							// Load the pointer into the register
						emitMovFromFrame(ctx.result_physical_reg, lhs_var_info->offset);
							// Now dereference: load from [register + 0]
						int value_size_bytes = ref_info->value_size_bits.value / 8;
						emitMovFromMemory(ctx.result_physical_reg, ctx.result_physical_reg, 0, value_size_bytes);
					} else if (ref_info.has_value()) {
							// This holds an address value directly (e.g. addressof) - load it as-is
						ctx.result_physical_reg = allocateRegisterWithSpilling();
						emitMovFromFrame(ctx.result_physical_reg, lhs_var_info->offset);
					} else if (lhs_var_info->is_array) {
							// Source is an array - use LEA to get its address (array-to-pointer decay)
						ctx.result_physical_reg = allocateRegisterWithSpilling();
						emitLeaFromFrame(ctx.result_physical_reg, lhs_var_info->offset);
					} else {
							// Not a reference, load normally
							// For integers, use regular MOV
						ctx.result_physical_reg = allocateRegisterWithSpilling();
						emitMovFromFrameBySize(ctx.result_physical_reg, lhs_var_info->offset, ctx.operand_size_in_bits);
					}
					regAlloc.flushSingleDirtyRegister(ctx.result_physical_reg);
				}
			}
		} else {
				// Not found in local variables - check if it's a global variable
			if (!std::holds_alternative<StringHandle>(bin_op.lhs.value)) {
				throw InternalError("Arithmetic left operand local id has no frame slot");
			}
			StringHandle lhs_var_op = std::get<StringHandle>(bin_op.lhs.value);
			std::string_view lhs_var_name = StringTable::getStringView(lhs_var_op);
			ctx.result_physical_reg = loadGlobalVariable(lhs_var_op, lhs_var_name, operand_type, ctx.operand_size_in_bits);

			if (ctx.result_physical_reg == X64Register::Count) {
				throw InternalError(std::string("Missing variable: ") + std::string(lhs_var_name));
			}
		}
	} else if (std::holds_alternative<TempVar>(bin_op.lhs.value)) {
		auto lhs_var_op = std::get<TempVar>(bin_op.lhs.value);
		auto lhs_stack_var_addr = getStackOffsetFromTempVar(lhs_var_op, bin_op.lhs.size_in_bits.value);
		if (auto lhs_reg = regAlloc.tryGetStackVariableRegister(lhs_stack_var_addr); lhs_reg.has_value()) {
			ctx.result_physical_reg = lhs_reg.value();
		} else {
			assert(variable_scopes.back().scope_stack_space <= lhs_stack_var_addr);

			if (is_floating_point_type(operand_type)) {
					// For float/double, allocate an XMM register
				ctx.result_physical_reg = allocateXMMRegisterWithSpilling();
				bool is_float = (operand_type == TypeCategory::Float);
				emitFloatMovFromFrame(ctx.result_physical_reg, lhs_stack_var_addr, is_float);
			} else {
					// Check if this is a reference - if so, we need to dereference it
				auto ref_info = getIndirectStackInfo(lhs_stack_var_addr);

				if (ref_info.has_value() && shouldImplicitlyDeref(ref_info.value())) {
						// This is a reference - load the pointer first, then dereference
					ctx.result_physical_reg = allocateRegisterWithSpilling();
						// Load the pointer into the register
					emitMovFromFrame(ctx.result_physical_reg, lhs_stack_var_addr);
						// Now dereference: load from [register + 0]
					int value_size_bits = ref_info->value_size_bits.value;
					OpCodeWithSize deref_opcodes;
					if (value_size_bits == 64) {
						deref_opcodes = generateMovFromMemory(ctx.result_physical_reg, ctx.result_physical_reg, 0);
					} else if (value_size_bits == 32) {
						deref_opcodes = generateMovFromMemory32(ctx.result_physical_reg, ctx.result_physical_reg, 0);
					} else if (value_size_bits == 16) {
						deref_opcodes = generateMovFromMemory16(ctx.result_physical_reg, ctx.result_physical_reg, 0);
					} else if (value_size_bits == 8) {
						deref_opcodes = generateMovFromMemory8(ctx.result_physical_reg, ctx.result_physical_reg, 0);
					} else {
							// Unsupported size - return default context
						FLASH_LOG_FORMAT(Codegen, Warning, "handleBinaryOp: Unsupported reference value size {} bits, skipping", value_size_bits);
						return ctx;
					}
					textSectionData.insert(textSectionData.end(), deref_opcodes.op_codes.begin(), deref_opcodes.op_codes.begin() + deref_opcodes.size_in_bytes);
				} else if (ref_info.has_value() && !shouldImplicitlyDeref(ref_info.value())) {
						// This holds an address value directly (from addressof) - load without dereferencing
					ctx.result_physical_reg = allocateRegisterWithSpilling();
					emitMovFromFrame(ctx.result_physical_reg, lhs_stack_var_addr);
				} else {
						// Not a reference, load normally with correct size
					ctx.result_physical_reg = allocateRegisterWithSpilling();
					emitMovFromFrameBySize(ctx.result_physical_reg, lhs_stack_var_addr, ctx.operand_size_in_bits);
				}
				regAlloc.flushSingleDirtyRegister(ctx.result_physical_reg);
			}
		}
	} else if (std::holds_alternative<unsigned long long>(bin_op.lhs.value)) {
			// LHS is a literal value
		auto lhs_value = std::get<unsigned long long>(bin_op.lhs.value);
		ctx.result_physical_reg = allocateRegisterWithSpilling();

			// Load the literal value into the register
			// Use the correct operand size for the move instruction
		uint8_t reg_num = static_cast<uint8_t>(ctx.result_physical_reg);

		if (ctx.operand_size_in_bits == 64) {
				// 64-bit: mov reg, imm64 with REX.W
			uint8_t rex_prefix = 0x48; // REX.W

				// For R8-R15, set REX.B bit
			if (reg_num >= 8) {
				rex_prefix |= 0x01; // Set REX.B
				reg_num &= 0x07; // Use lower 3 bits for opcode
			}

			std::array<uint8_t, 10> movInst = {rex_prefix, static_cast<uint8_t>(0xB8 + reg_num), 0, 0, 0, 0, 0, 0, 0, 0};
			std::memcpy(&movInst[2], &lhs_value, sizeof(lhs_value));
			textSectionData.insert(textSectionData.end(), movInst.begin(), movInst.end());
		} else {
				// 32-bit (or smaller): mov r32, imm32
				// Only use REX if we need extended registers (R8-R15)
			bool needs_rex = (reg_num >= 8);

			if (needs_rex) {
				uint8_t rex_prefix = 0x40; // Base REX (no REX.W for 32-bit)
				rex_prefix |= 0x01; // Set REX.B
				textSectionData.push_back(rex_prefix);
				reg_num &= 0x07; // Use lower 3 bits for opcode
			}

				// mov r32, imm32: opcode B8+r, imm32
			textSectionData.push_back(static_cast<uint8_t>(0xB8 + reg_num));
			uint32_t imm32 = static_cast<uint32_t>(lhs_value);
			textSectionData.push_back(imm32 & 0xFF);
			textSectionData.push_back((imm32 >> 8) & 0xFF);
			textSectionData.push_back((imm32 >> 16) & 0xFF);
			textSectionData.push_back((imm32 >> 24) & 0xFF);
		}
	} else if (std::holds_alternative<double>(bin_op.lhs.value)) {
			// LHS is a floating-point literal value
		auto lhs_value = std::get<double>(bin_op.lhs.value);
		ctx.result_physical_reg = allocateXMMRegisterWithSpilling();

			// For floating-point, we need to load the value into an XMM register
			// Strategy: Load the bit pattern as integer into a GPR, then move to XMM
			// 1. Load double bits into a GPR using movabs
			// 2. Move from GPR to XMM using movq

		uint64_t bits;
		std::memcpy(&bits, &lhs_value, sizeof(bits));

			// Allocate a temporary GPR for the bit pattern
		X64Register temp_gpr = allocateRegisterWithSpilling();

			// movabs temp_gpr, imm64 (load bit pattern)
		uint8_t rex_prefix = 0x48; // REX.W
		uint8_t reg_num = static_cast<uint8_t>(temp_gpr);

			// For R8-R15, set REX.B bit
		if (reg_num >= 8) {
			rex_prefix |= 0x01; // Set REX.B
			reg_num &= 0x07; // Use lower 3 bits for opcode
		}

		std::array<uint8_t, 10> movInst = {rex_prefix, static_cast<uint8_t>(0xB8 + reg_num), 0, 0, 0, 0, 0, 0, 0, 0};
		std::memcpy(&movInst[2], &bits, sizeof(bits));
		textSectionData.insert(textSectionData.end(), movInst.begin(), movInst.end());

			// movq xmm, r64 (66 REX.W 0F 6E /r) - move from GPR to XMM
		std::array<uint8_t, 5> movqInst = {0x66, 0x48, 0x0F, 0x6E, 0xC0};
		uint8_t xmm_num = xmm_modrm_bits(ctx.result_physical_reg);
		uint8_t gpr_num = static_cast<uint8_t>(temp_gpr);
		if (xmm_num >= 8) {
			movqInst[1] |= 0x04; // REX.R
		}
		if (gpr_num >= 8) {
			movqInst[1] |= 0x01; // REX.B
		}
		movqInst[4] = 0xC0 + ((xmm_num & 0x07) << 3) + (gpr_num & 0x07);
		textSectionData.insert(textSectionData.end(), movqInst.begin(), movqInst.end());

			// Release the temporary GPR
		regAlloc.release(temp_gpr);
	}

	ctx.rhs_physical_reg = X64Register::Count;
	if (std::holds_alternative<StringHandle>(bin_op.rhs.value) || std::holds_alternative<LocalVarId>(bin_op.rhs.value)) {
		const VariableKey rhs_key = variableKeyOf(bin_op.rhs.value).value();
		const VariableInfo* rhs_var_info = findVariableInfo(rhs_key);
		if (rhs_var_info != nullptr) {
			if (auto var_reg = regAlloc.tryGetStackVariableRegister(rhs_var_info->offset); var_reg.has_value()) {
				ctx.rhs_physical_reg = var_reg.value(); // value is already in a register, we can use it without a move!
			} else {
				assert(variable_scopes.back().scope_stack_space <= rhs_var_info->offset);

				if (is_floating_point_type(operand_type)) {
						// For float/double, allocate an XMM register
					ctx.rhs_physical_reg = allocateXMMRegisterWithSpilling(ctx.result_physical_reg);
					bool is_float = (operand_type == TypeCategory::Float);
					emitFloatMovFromFrame(ctx.rhs_physical_reg, rhs_var_info->offset, is_float);
				} else {
						// Check if this is a reference - if so, we need to dereference it
					auto ref_info = getIndirectStackInfo(rhs_var_info->offset);
					if (ref_info.has_value() && shouldImplicitlyDeref(ref_info.value())) {
							// This is a reference - load the pointer first, then dereference
						ctx.rhs_physical_reg = allocateRegisterWithSpilling();

							// If RHS register conflicts with result register, we need to handle it
							// Strategy: Keep LHS in its register, allocate a fresh register for RHS
						if (ctx.rhs_physical_reg == ctx.result_physical_reg) {
								// Allocate a NEW register for RHS, excluding the LHS register
							ctx.rhs_physical_reg = allocateRegisterWithSpilling(ctx.result_physical_reg);
						}

							// Load the pointer into the register
						emitMovFromFrame(ctx.rhs_physical_reg, rhs_var_info->offset);
							// Now dereference: load from [register + 0]
						int value_size_bytes = ref_info->value_size_bits.value / 8;
						emitMovFromMemory(ctx.rhs_physical_reg, ctx.rhs_physical_reg, 0, value_size_bytes);
					} else if (ref_info.has_value()) {
							// This holds an address value directly (e.g. addressof) - load it as-is
						ctx.rhs_physical_reg = allocateRegisterWithSpilling();

						if (ctx.rhs_physical_reg == ctx.result_physical_reg) {
							ctx.rhs_physical_reg = allocateRegisterWithSpilling(ctx.result_physical_reg);
						}

						emitMovFromFrame(ctx.rhs_physical_reg, rhs_var_info->offset);
					} else {
							// Not a reference, load normally
							// For integers, use regular MOV
						ctx.rhs_physical_reg = allocateRegisterWithSpilling();

							// If RHS register conflicts with result register, we need to handle it
							// Strategy: Keep LHS in its register, allocate a fresh register for RHS
						if (ctx.rhs_physical_reg == ctx.result_physical_reg) {
								// Allocate a NEW register for RHS, excluding the LHS register
							ctx.rhs_physical_reg = allocateRegisterWithSpilling(ctx.result_physical_reg);
						}

							// Use the RHS's actual size for loading, not the LHS/operand size
							// This is important when types are mixed (e.g., int + long)
						emitMovFromFrameBySize(ctx.rhs_physical_reg, rhs_var_info->offset, bin_op.rhs.size_in_bits.value);
					}
					regAlloc.flushSingleDirtyRegister(ctx.rhs_physical_reg);
				}
			}
		} else {
				// Not found in local variables - check if it's a global variable
			if (!std::holds_alternative<StringHandle>(bin_op.rhs.value)) {
				throw InternalError("Arithmetic right operand local id has no frame slot");
			}
			StringHandle rhs_var_op = std::get<StringHandle>(bin_op.rhs.value);
			std::string_view rhs_var_name = StringTable::getStringView(rhs_var_op);
			ctx.rhs_physical_reg = loadGlobalVariable(rhs_var_op, rhs_var_name, operand_type, bin_op.rhs.size_in_bits.value, ctx.result_physical_reg);

			if (ctx.rhs_physical_reg == X64Register::Count) {
				throw InternalError(std::string("Missing variable: ") + std::string(rhs_var_name));
			}
		}
	} else if (std::holds_alternative<TempVar>(bin_op.rhs.value)) {
		auto rhs_var_op = std::get<TempVar>(bin_op.rhs.value);
		auto rhs_stack_var_addr = getStackOffsetFromTempVar(rhs_var_op, bin_op.rhs.size_in_bits.value);
		if (auto rhs_reg = regAlloc.tryGetStackVariableRegister(rhs_stack_var_addr); rhs_reg.has_value()) {
			ctx.rhs_physical_reg = rhs_reg.value();
		} else {
			assert(variable_scopes.back().scope_stack_space <= rhs_stack_var_addr);

			if (is_floating_point_type(operand_type)) {
					// For float/double, allocate an XMM register
				ctx.rhs_physical_reg = allocateXMMRegisterWithSpilling(ctx.result_physical_reg);
				bool is_float = (operand_type == TypeCategory::Float);
				emitFloatMovFromFrame(ctx.rhs_physical_reg, rhs_stack_var_addr, is_float);
			} else {
					// Check if this is a reference - if so, we need to dereference it
				auto ref_info = getIndirectStackInfo(rhs_stack_var_addr);

				if (ref_info.has_value() && shouldImplicitlyDeref(ref_info.value())) {
						// This is a reference - load the pointer first, then dereference
					ctx.rhs_physical_reg = allocateRegisterWithSpilling();

						// If RHS register conflicts with result register, we need to handle it
						// Strategy: Keep LHS in its register, allocate a fresh register for RHS
					if (ctx.rhs_physical_reg == ctx.result_physical_reg) {
							// Allocate a NEW register for RHS, excluding the LHS register
						ctx.rhs_physical_reg = allocateRegisterWithSpilling(ctx.result_physical_reg);
					}

						// Load the pointer into the register
					emitMovFromFrame(ctx.rhs_physical_reg, rhs_stack_var_addr);
						// Now dereference: load from [register + 0]
					int value_size_bytes = ref_info->value_size_bits.value / 8;
					emitMovFromMemory(ctx.rhs_physical_reg, ctx.rhs_physical_reg, 0, value_size_bytes);
				} else if (ref_info.has_value()) {
						// This holds an address value directly (e.g. addressof) - load it as-is
					ctx.rhs_physical_reg = allocateRegisterWithSpilling();

					if (ctx.rhs_physical_reg == ctx.result_physical_reg) {
						ctx.rhs_physical_reg = allocateRegisterWithSpilling(ctx.result_physical_reg);
					}

					emitMovFromFrame(ctx.rhs_physical_reg, rhs_stack_var_addr);
				} else {
						// Not a reference, load normally with correct size
					ctx.rhs_physical_reg = allocateRegisterWithSpilling();

						// If RHS register conflicts with result register, we need to handle it
						// Strategy: Keep LHS in its register, allocate a fresh register for RHS
					if (ctx.rhs_physical_reg == ctx.result_physical_reg) {
							// Allocate a NEW register for RHS, excluding the LHS register
						ctx.rhs_physical_reg = allocateRegisterWithSpilling(ctx.result_physical_reg);
					}

						// Use the RHS's actual size for loading, not the LHS/operand size
						// This is important when types are mixed (e.g., int + long)
					emitMovFromFrameBySize(ctx.rhs_physical_reg, rhs_stack_var_addr, bin_op.rhs.size_in_bits.value);
				}
				regAlloc.flushSingleDirtyRegister(ctx.rhs_physical_reg);
			}
		}
	} else if (std::holds_alternative<unsigned long long>(bin_op.rhs.value)) {
			// RHS is a literal value
		auto rhs_value = std::get<unsigned long long>(bin_op.rhs.value);
		ctx.rhs_physical_reg = allocateRegisterWithSpilling();

			// If RHS register conflicts with result register, we need to handle it
			// Strategy: Keep LHS in its register, allocate a fresh register for RHS
		if (ctx.rhs_physical_reg == ctx.result_physical_reg) {
				// Allocate a NEW register for RHS, excluding the LHS register
			ctx.rhs_physical_reg = allocateRegisterWithSpilling(ctx.result_physical_reg);
		}

			// Load the literal value into the register
			// Use the correct operand size for the move instruction
		uint8_t reg_num = static_cast<uint8_t>(ctx.rhs_physical_reg);

		if (ctx.operand_size_in_bits == 64) {
				// 64-bit: mov reg, imm64 with REX.W
			uint8_t rex_prefix = 0x48; // REX.W

				// For R8-R15, set REX.B bit
			if (reg_num >= 8) {
				rex_prefix |= 0x01; // Set REX.B
				reg_num &= 0x07; // Use lower 3 bits for opcode
			}

			std::array<uint8_t, 10> movInst = {rex_prefix, static_cast<uint8_t>(0xB8 + reg_num), 0, 0, 0, 0, 0, 0, 0, 0};
			std::memcpy(&movInst[2], &rhs_value, sizeof(rhs_value));
			textSectionData.insert(textSectionData.end(), movInst.begin(), movInst.end());
		} else {
				// 32-bit (or smaller): mov r32, imm32
				// Only use REX if we need extended registers (R8-R15)
			bool needs_rex = (reg_num >= 8);

			if (needs_rex) {
				uint8_t rex_prefix = 0x40; // Base REX (no REX.W for 32-bit)
				rex_prefix |= 0x01; // Set REX.B
				textSectionData.push_back(rex_prefix);
				reg_num &= 0x07; // Use lower 3 bits for opcode
			}

				// mov r32, imm32: opcode B8+r, imm32
			textSectionData.push_back(static_cast<uint8_t>(0xB8 + reg_num));
			uint32_t imm32 = static_cast<uint32_t>(rhs_value);
			textSectionData.push_back(imm32 & 0xFF);
			textSectionData.push_back((imm32 >> 8) & 0xFF);
			textSectionData.push_back((imm32 >> 16) & 0xFF);
			textSectionData.push_back((imm32 >> 24) & 0xFF);
		}
	} else if (std::holds_alternative<double>(bin_op.rhs.value)) {
			// RHS is a floating-point literal value
		auto rhs_value = std::get<double>(bin_op.rhs.value);
		ctx.rhs_physical_reg = allocateXMMRegisterWithSpilling(ctx.result_physical_reg);

			// For floating-point, we need to load the value into an XMM register
			// Strategy: Load the bit pattern as integer into a GPR, then move to XMM
			// 1. Load bits into a GPR using movabs
			// 2. Move from GPR to XMM using movq (for double) or movd (for float)

			// Allocate a temporary GPR for the bit pattern
		X64Register temp_gpr = allocateRegisterWithSpilling();

		if (operand_type == TypeCategory::Float) {
				// For float (single precision), convert double to float and get 32-bit representation
			float float_value = static_cast<float>(rhs_value);
			uint32_t bits;
			std::memcpy(&bits, &float_value, sizeof(bits));

				// mov temp_gpr_32, imm32 (load 32-bit bit pattern)
			uint8_t reg_num = static_cast<uint8_t>(temp_gpr);

				// For R8-R15, we need a REX prefix with REX.B set
			if (reg_num >= 8) {
				textSectionData.push_back(0x41); // REX.B
				reg_num &= 0x07; // Use lower 3 bits for opcode
			}

			std::array<uint8_t, 5> movInst = {static_cast<uint8_t>(0xB8 + reg_num), 0, 0, 0, 0};
			std::memcpy(&movInst[1], &bits, sizeof(bits));
			textSectionData.insert(textSectionData.end(), movInst.begin(), movInst.end());

				// movd xmm, r32 (66 0F 6E /r) - move 32-bit from GPR to XMM
			std::array<uint8_t, 4> movdInst = {0x66, 0x0F, 0x6E, 0xC0};
				// Add REX prefix if either XMM or GPR is extended
			uint8_t xmm_num = xmm_modrm_bits(ctx.rhs_physical_reg);
			uint8_t gpr_num = static_cast<uint8_t>(temp_gpr);
			if (xmm_num >= 8 || gpr_num >= 8) {
				uint8_t rex = 0x40;
				if (xmm_num >= 8)
					rex |= 0x04; // REX.R
				if (gpr_num >= 8)
					rex |= 0x01; // REX.B
				textSectionData.push_back(rex);
			}
			movdInst[3] = 0xC0 + ((xmm_num & 0x07) << 3) + (gpr_num & 0x07);
			textSectionData.insert(textSectionData.end(), movdInst.begin(), movdInst.end());
		} else {
				// For double, load 64-bit representation
			uint64_t bits;
			std::memcpy(&bits, &rhs_value, sizeof(bits));

				// movabs temp_gpr, imm64 (load bit pattern)
			uint8_t rex_prefix = 0x48; // REX.W
			uint8_t reg_num = static_cast<uint8_t>(temp_gpr);

				// For R8-R15, set REX.B bit
			if (reg_num >= 8) {
				rex_prefix |= 0x01; // Set REX.B
				reg_num &= 0x07; // Use lower 3 bits for opcode
			}

			std::array<uint8_t, 10> movInst = {rex_prefix, static_cast<uint8_t>(0xB8 + reg_num), 0, 0, 0, 0, 0, 0, 0, 0};
			std::memcpy(&movInst[2], &bits, sizeof(bits));
			textSectionData.insert(textSectionData.end(), movInst.begin(), movInst.end());

				// movq xmm, r64 (66 REX.W 0F 6E /r) - move from GPR to XMM
			std::array<uint8_t, 5> movqInst = {0x66, 0x48, 0x0F, 0x6E, 0xC0};
			uint8_t xmm_num = xmm_modrm_bits(ctx.rhs_physical_reg);
			uint8_t gpr_num = static_cast<uint8_t>(temp_gpr);
			if (xmm_num >= 8) {
				movqInst[1] |= 0x04; // REX.R
			}
			if (gpr_num >= 8) {
				movqInst[1] |= 0x01; // REX.B
			}
			movqInst[4] = 0xC0 + ((xmm_num & 0x07) << 3) + (gpr_num & 0x07);
			textSectionData.insert(textSectionData.end(), movqInst.begin(), movqInst.end());
		}

			// Release the temporary GPR
		regAlloc.release(temp_gpr);
	}

		// If result register hasn't been allocated yet (e.g., LHS is a literal), allocate one now
	if (ctx.result_physical_reg == X64Register::Count) {
		if (isIrFloatingPointType(ctx.result_value.effectiveIrType())) {
			ctx.result_physical_reg = allocateXMMRegisterWithSpilling();
		} else {
			ctx.result_physical_reg = allocateRegisterWithSpilling();
		}
	}

	if (std::holds_alternative<TempVar>(ctx.result_value.value)) {
		const TempVar temp_var = std::get<TempVar>(ctx.result_value.value);
		const int32_t stack_offset = getStackOffsetFromTempVar(temp_var);
			// Only set stack variable offset for allocated registers (not XMM0/XMM1 used directly)
		if (ctx.result_physical_reg < X64Register::XMM0 || regAlloc.is_allocated(ctx.result_physical_reg)) {
				// IMPORTANT: Before reassigning this register to the result TempVar's offset,
				// we must flush its current value to the OLD offset if it was dirty.
				// This happens when the LHS operand was in a register that we're reusing for the result.
				// Without flushing, the LHS value would be lost (crucial for post-increment).
			auto& reg_info = regAlloc.registers[static_cast<int>(ctx.result_physical_reg)];
			if (reg_info.isDirty && reg_info.stackVariableOffset != INT_MIN &&
				reg_info.stackVariableOffset != stack_offset) {
				FLASH_LOG_FORMAT(Codegen, Debug, "FLUSHING dirty reg {} from old offset {} to new offset {}, size={}",
								 static_cast<int>(ctx.result_physical_reg), reg_info.stackVariableOffset, stack_offset, reg_info.size_in_bits);
					// Use the actual register size from reg_info, not hardcoded 64 bits
				emitMovToFrameSized(
					SizedRegister{ctx.result_physical_reg, static_cast<uint8_t>(reg_info.size_in_bits.value), false},
					SizedStackSlot{reg_info.stackVariableOffset, reg_info.size_in_bits.value, false});
			}
			regAlloc.set_stack_variable_offset(ctx.result_physical_reg, stack_offset, ctx.result_value.size_in_bits.value);
		}
	}

		// Final safety check: if LHS and RHS ended up in the same register, we need to fix it
		// This can happen when all registers are in use and spilling picks the same register twice
	if (ctx.result_physical_reg == ctx.rhs_physical_reg && !isIrFloatingPointType(ctx.result_value.effectiveIrType())) {
			// Get the LHS variable's stack location and reload it into a different register
		auto& reg_info = regAlloc.registers[static_cast<int>(ctx.result_physical_reg)];
		if (reg_info.stackVariableOffset != INT_MIN) {
				// Allocate a fresh register for LHS and reload it from the stack
			X64Register new_lhs_reg = allocateRegisterWithSpilling();
			emitMovFromFrameBySize(new_lhs_reg, reg_info.stackVariableOffset, reg_info.size_in_bits.value);

				// Update tracking: the new register now holds the LHS variable
			regAlloc.set_stack_variable_offset(new_lhs_reg, reg_info.stackVariableOffset, reg_info.size_in_bits.value);
			regAlloc.registers[static_cast<int>(new_lhs_reg)].isDirty = reg_info.isDirty;

				// Clear the old register's tracking (it now only holds RHS)
			regAlloc.registers[static_cast<int>(ctx.result_physical_reg)].stackVariableOffset = INT_MIN;
			regAlloc.registers[static_cast<int>(ctx.result_physical_reg)].isDirty = false;

			ctx.result_physical_reg = new_lhs_reg;
		}
	}

	return ctx;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::storeArithmeticResult(const typename IrToObjConverter<TWriterClass>::ArithmeticOperationContext& ctx, X64Register source_reg) {
		// Use the result register by default, or the specified source register (e.g., RAX for division)
	X64Register actual_source_reg = (source_reg == X64Register::Count) ? ctx.result_physical_reg : source_reg;

		// Check if we're dealing with floating-point types
	bool is_float_type = isIrFloatingPointType(ctx.result_value.effectiveIrType());

		// Track whether we should release the source register after storing
	bool should_release_source = false;

		// Determine the final destination of the result (register or memory)
	if (std::holds_alternative<StringHandle>(ctx.result_value.value) || std::holds_alternative<LocalVarId>(ctx.result_value.value)) {
			// If the result is a named variable, find its stack offset.
		const VariableKey result_key = variableKeyOf(ctx.result_value.value).value();
		const VariableInfo* result_info = findVariableInfo(result_key);
		if (result_info == nullptr) {
			throw InternalError("Arithmetic result names an unallocated variable");
		}
		int final_result_offset = result_info->offset;

			// Check if this is a reference - if so, we need to store through the pointer
		auto ref_info = getIndirectStackInfo(final_result_offset);
		if (ref_info.has_value() && shouldImplicitlyDeref(ref_info.value())) {
				// This is a reference - load the pointer, then store the value through it
			X64Register ptr_reg = allocateRegisterWithSpilling();
				// Load the pointer into the register
			emitMovFromFrame(ptr_reg, final_result_offset);
				// Now store the value through the pointer: [ptr_reg + 0] = actual_source_reg
			int value_size_bits = ref_info->value_size_bits.value;
			int value_size_bytes = value_size_bits / 8;
			emitStoreToMemory(textSectionData, actual_source_reg, ptr_reg, 0, value_size_bytes);
			regAlloc.release(ptr_reg);
		} else {
				// Not a reference, store normally
				// Store the computed result from actual_source_reg to memory
			if (is_float_type) {
					// Use SSE movss/movsd for float/double
				bool is_single_precision = (ctx.result_value.effectiveIrType() == IrType::Float);
				emitFloatMovToFrame(actual_source_reg, final_result_offset, is_single_precision);
			} else {
				emitMovToFrameSized(
					SizedRegister{actual_source_reg, 64, false},	 // source: 64-bit register
					SizedStackSlot{final_result_offset, ctx.result_value.size_in_bits, ctx.result_value.is_signed}  // dest
				);
			}
		}
			// For named variables, we can release the source register since the value is now in memory
		should_release_source = true;
	} else if (std::holds_alternative<TempVar>(ctx.result_value.value)) {
		auto res_var_op = std::get<TempVar>(ctx.result_value.value);
		auto res_stack_var_addr = getStackOffsetFromTempVar(res_var_op, ctx.result_value.size_in_bits.value);

			// Check if this is a reference - if so, we need to store through the pointer
		auto ref_info = getIndirectStackInfo(res_stack_var_addr);
		if (ref_info.has_value() && shouldImplicitlyDeref(ref_info.value())) {
				// This is a reference - load the pointer, then store the value through it
			X64Register ptr_reg = allocateRegisterWithSpilling();
				// Load the pointer into the register
			emitMovFromFrame(ptr_reg, res_stack_var_addr);
				// Now store the value through the pointer: [ptr_reg + 0] = actual_source_reg
			int value_size_bits = ref_info->value_size_bits.value;
			int value_size_bytes = value_size_bits / 8;
			emitStoreToMemory(textSectionData, actual_source_reg, ptr_reg, 0, value_size_bytes);
			regAlloc.release(ptr_reg);
			should_release_source = true;
		} else {
				// Not a reference, handle as before
				// IMPORTANT: Clear any stale register mappings for this stack variable BEFORE checking
				// This prevents using an old register value that was from a previous unrelated operation
			for (size_t i = 0; i < regAlloc.registers.size(); ++i) {
				auto& r = regAlloc.registers[i];
				if (r.stackVariableOffset == res_stack_var_addr && r.reg != actual_source_reg) {
					r.stackVariableOffset = INT_MIN; // Clear the mapping
					r.isDirty = false;
				}
			}

			if (auto res_reg = regAlloc.tryGetStackVariableRegister(res_stack_var_addr); res_reg.has_value()) {
				if (res_reg != actual_source_reg) {
					if (is_float_type) {
							// For float types, use SSE mov instructions for register-to-register moves
						bool is_double = (ctx.result_value.effectiveIrType() == IrType::Double);
						emitFloatMovRegToReg(res_reg.value(), actual_source_reg, is_double);
					} else {
						auto moveFromRax = regAlloc.get_reg_reg_move_op_code(res_reg.value(), actual_source_reg, ctx.result_value.size_in_bits.value / 8);
						textSectionData.insert(textSectionData.end(), moveFromRax.op_codes.begin(), moveFromRax.op_codes.begin() + moveFromRax.size_in_bytes);
					}
				}
					// Result is already in the correct register, no move needed
					// For floating-point types, we MUST also write to memory even when register is correct
					// because the return handling will load from memory (XMM registers aren't fully tracked)
				if (is_float_type) {
					bool is_single_precision = (ctx.result_value.effectiveIrType() == IrType::Float);
					emitFloatMovToFrame(actual_source_reg, res_stack_var_addr, is_single_precision);
				} else {
					emitMovToFrameSized(
						SizedRegister{actual_source_reg, 64, false},
						SizedStackSlot{res_stack_var_addr, ctx.result_value.size_in_bits.value, ctx.result_value.is_signed});
				}
					// Can release source register since result is now tracked in the destination register
				should_release_source = true;
			} else {
					// Temp variable not currently in a register - keep it in actual_source_reg instead of spilling
					// NOTE: The flushing of old register values is now handled in setupAndLoadArithmeticOperation
					// before the register is reassigned to the result TempVar's offset.

					// Tell the register allocator that this register now holds this temp variable
				assert(variable_scopes.back().scope_stack_space <= res_stack_var_addr);
				regAlloc.set_stack_variable_offset(actual_source_reg, res_stack_var_addr, ctx.result_value.size_in_bits.value);

					// For floating-point types, we MUST write to memory immediately because the register
					// allocator doesn't properly track XMM registers across all operations.
					// Without this, subsequent loads from the stack location will read garbage.
				if (is_float_type) {
					bool is_single_precision = (ctx.result_value.effectiveIrType() == IrType::Float);
					emitFloatMovToFrame(actual_source_reg, res_stack_var_addr, is_single_precision);
				} else {
					emitMovToFrameSized(
						SizedRegister{actual_source_reg, 64, false},
						SizedStackSlot{res_stack_var_addr, ctx.result_value.size_in_bits.value, ctx.result_value.is_signed});
				}
					// Keep the value in the register for subsequent operations
					// DON'T release the source register for integer temps - keeping value in register for optimization
				should_release_source = false;
			}
		}

	} else {
		throw InternalError("Unhandled destination type");
	}

	if (source_reg != X64Register::Count && should_release_source) {
		regAlloc.release(source_reg);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::groupInstructionsByFunction(const Ir& ir) {
	function_spans.clear();
	std::string_view current_func_name;
	size_t current_func_start = 0;

	const auto& instructions = ir.getInstructions();

	for (size_t i = 0; i < instructions.size(); ++i) {
		const auto& instruction = instructions[i];
		if (instruction.getOpcode() == IrOpcode::FunctionDecl) {
				// Save previous function's span
			if (!current_func_name.empty()) {
				function_spans[std::string(current_func_name)] = std::span<const IrInstruction>(
					&instructions[current_func_start], i - current_func_start);
			}

				// Extract function name from typed payload
			const auto& func_decl = instruction.getTypedPayload<FunctionDeclOp>();
				// Use mangled name if available (for member functions like lambda operator()),
				// otherwise use function_name (Phase 4: Use helpers)
			StringHandle mangled_handle = func_decl.getMangledName();
			StringHandle func_name_handle = func_decl.getFunctionName();
			current_func_name = mangled_handle.handle != 0 ? StringTable::getStringView(mangled_handle) : StringTable::getStringView(func_name_handle);
			current_func_start = i + 1; // Instructions start after FunctionDecl
		}
	}

		// Save the last function's span
	if (!current_func_name.empty()) {
		function_spans[std::string(current_func_name)] = std::span<const IrInstruction>(
			&instructions[current_func_start], instructions.size() - current_func_start);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::setIndirectStorageInfo(int32_t stack_offset,
															TypeIndex value_type_index,
															int value_size_bits,
															bool is_rvalue_ref,
															bool holds_address_only,
															TempVar temp_var) {

	IndirectStorageInfo info{
		.value_type_index = value_type_index,
		.ir_type = toIrType(value_type_index.category()),
		.value_size_bits = SizeInBits{value_size_bits},
		.is_rvalue_reference = is_rvalue_ref,
		.holds_address_only = holds_address_only};

	if (temp_var.var_number == 0) {
		indirect_stack_info_[stack_offset] = info;
	} else {
		tempvar_indirect_stack_info_[stack_offset] = info;
		current_function_tempvar_indirect_info_[temp_var.var_number] = info;
	}

		// Sync TempVar metadata with stack storage info
	if (temp_var.var_number != 0) {
		reference_temp_var_numbers_.push_back(temp_var.var_number);
		if (holds_address_only) {
			ValueCategory cat = is_rvalue_ref ? ValueCategory::XValue : ValueCategory::PRValue;
			setTempVarMetadata(temp_var, TempVarMetadata::makeAddressOnly(value_type_index, SizeInBits{value_size_bits}, cat));
		} else {
			ValueCategory category = is_rvalue_ref ? ValueCategory::XValue : ValueCategory::LValue;
			setTempVarMetadata(temp_var, TempVarMetadata::makeReference(value_type_index, SizeInBits{value_size_bits}, category));
		}
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::clearFunctionTempVarMetadata() {
	indirect_stack_info_.clear();
	tempvar_indirect_stack_info_.clear();
	nrvo_local_offsets_.clear();
	current_function_tempvar_indirect_info_.clear();
	for (size_t var_num : reference_temp_var_numbers_) {
		GlobalTempVarMetadataStorage::instance().clearEntry(var_num);
	}
	reference_temp_var_numbers_.clear();
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::setReferenceInfo(int32_t stack_offset, TypeIndex value_type_index, int value_size_bits, bool is_rvalue_ref, TempVar temp_var) {
	setIndirectStorageInfo(stack_offset, value_type_index, value_size_bits, is_rvalue_ref, false, temp_var);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::setAddressOnlyInfo(int32_t stack_offset, TypeIndex value_type_index, int value_size_bits, TempVar temp_var) {
	setIndirectStorageInfo(stack_offset, value_type_index, value_size_bits, false, true, temp_var);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::registerObjectReferenceCallResult(int32_t stack_offset, TypeIndex value_type_index, SizeInBits referenced_value_size_in_bits, bool returns_reference, bool returns_rvalue_reference) {
	if (!returns_reference || value_type_index.category() == TypeCategory::Function) {
		return;
	}

	setReferenceInfo(
		stack_offset,
		value_type_index,
		referenced_value_size_in_bits.value,
		returns_rvalue_reference,
		TempVar{0});
}

template <class TWriterClass>
std::optional<typename IrToObjConverter<TWriterClass>::IndirectStorageInfo> IrToObjConverter<TWriterClass>::getIndirectStackInfo(int32_t stack_offset) const {
	auto it = indirect_stack_info_.find(stack_offset);
	if (it != indirect_stack_info_.end()) {
		return it->second;
	}

	auto tempvar_it = tempvar_indirect_stack_info_.find(stack_offset);
	if (tempvar_it != tempvar_indirect_stack_info_.end()) {
		return tempvar_it->second;
	}

	return std::nullopt;
}

template <class TWriterClass>
std::optional<typename IrToObjConverter<TWriterClass>::IndirectStorageInfo> IrToObjConverter<TWriterClass>::getTempVarIndirectStackInfo(int32_t stack_offset) const {
	auto it = tempvar_indirect_stack_info_.find(stack_offset);
	if (it != tempvar_indirect_stack_info_.end()) {
		return it->second;
	}

	return std::nullopt;
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::hasIndirectStackStorage(int32_t stack_offset) const {
	// Same two channels getIndirectStackInfo() consults, queried without
	// materializing the IndirectStorageInfo payload for a boolean answer.
	if (indirect_stack_info_.find(stack_offset) != indirect_stack_info_.end()) {
		return true;
	}
	return tempvar_indirect_stack_info_.find(stack_offset) != tempvar_indirect_stack_info_.end();
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::shouldImplicitlyDeref(const typename IrToObjConverter<TWriterClass>::IndirectStorageInfo& info) const {
	return !info.holds_address_only;
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::isPointerBaseStorage(int32_t stack_offset, TempVar temp_var) const {
	if (isStackAllocatedObject(temp_var)) {
		return false;
	}
		// Check stack-offset map first (covers named variables including 'this')
	if (hasIndirectStackStorage(stack_offset)) {
		return true;
	}
		// Check TempVar metadata if provided
	if (temp_var.var_number != 0) {
		if (isTempVarReference(temp_var) || isTempVarAddressOnly(temp_var)) {
			return true;
		}
	}
	return false;
}

template <class TWriterClass>
std::string IrToObjConverter<TWriterClass>::buildDestructorMangledName(const StructTypeInfo& si, NameMangling::DestructorVariant variant) {
	for (const auto& mf : si.member_functions) {
		if (mf.is_destructor) {
			std::string_view class_sv = StringTable::getStringView(si.getName());
			return buildDestructorMangledNameFromString(class_sv, variant);
		}
	}
	return {};
}

template <class TWriterClass>
std::string IrToObjConverter<TWriterClass>::buildDestructorMangledNameFromString(std::string_view class_sv, NameMangling::DestructorVariant variant) {
	if constexpr (std::is_same_v<TWriterClass, ObjectFileWriter>) {
		if (NameMangling::g_mangling_style == NameMangling::ManglingStyle::MSVC) {
			const auto owner_name = StringTable::getOrInternStringHandle(class_sv);
			return std::string(NameMangling::generateMsvcDestructorBodyName(owner_name, variant).view());
		}
	}
	if (NameMangling::g_mangling_style == NameMangling::ManglingStyle::Itanium) {
		const auto owner_name = StringTable::getOrInternStringHandle(class_sv);
		const TypeInfo* const owner = findTypeByName(owner_name);
		const StructTypeInfo* const record = owner != nullptr ? owner->getStructInfo() : nullptr;
		const StructMemberFunction* const destructor = record != nullptr ? record->findDestructor() : nullptr;
		// A class without virtual bases shares one body between complete and
		// base destruction; only split classes publish a distinct D2 symbol.
		const bool split = record != nullptr && !record->virtual_bases.empty();
		const auto effective_variant = variant == NameMangling::DestructorVariant::BaseObject && !split
			? NameMangling::DestructorVariant::CompleteObject : variant;
		if (destructor != nullptr) {
			const auto& declaration = destructor->function_decl.as<DestructorDeclarationNode>();
			return std::string(NameMangling::generateDestructorVariantName(declaration, effective_variant).view());
		}
		return std::string(NameMangling::generateImplicitDestructorName(owner_name, effective_variant).view());
	}
	std::string class_name_str(class_sv);
	std::string func_name = "~" + class_name_str;
	size_t colon_pos = class_sv.rfind("::");
	if (colon_pos != std::string_view::npos) {
		func_name = "~" + class_name_str.substr(colon_pos + 2);
		class_name_str = class_name_str.substr(0, colon_pos);
	}
	std::vector<TypeSpecifierNode> empty_params;
	TypeSpecifierNode void_return(TypeCategory::Void, TypeQualifier::None, 0, Token{}, CVQualifier::None);
	ObjectFileWriter::FunctionSignature sig(void_return, empty_params);
	sig.class_name = class_name_str;
	return std::string(writer.generateMangledName(func_name, sig));
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::hasIndirectStorage(TempVar temp_var, int32_t stack_offset) const {
	if (temp_var.var_number != 0 && isTempVarReference(temp_var)) {
		return true;
	}

	return hasIndirectStackStorage(stack_offset);
}

template <class TWriterClass>
std::optional<typename IrToObjConverter<TWriterClass>::IndirectStorageInfo> IrToObjConverter<TWriterClass>::getReferenceInfo(TempVar temp_var, int32_t stack_offset) const {
	if (temp_var.var_number != 0) {
		auto current_function_it = current_function_tempvar_indirect_info_.find(temp_var.var_number);
		if (current_function_it != current_function_tempvar_indirect_info_.end()) {
			return current_function_it->second;
		}

			// Check TempVar metadata next
		if (isTempVarReference(temp_var)) {
			TypeCategory vt = getTempVarValueType(temp_var);
			return IndirectStorageInfo{
				.value_type_index = TypeIndex{0, vt},
				.ir_type = toIrType(vt),
				.value_size_bits = SizeInBits{getTempVarValueSizeBits(temp_var)},
				.is_rvalue_reference = isTempVarRValueReference(temp_var),
				.holds_address_only = false};
		}
		if (isTempVarAddressOnly(temp_var)) {
			TypeCategory vt = getTempVarValueType(temp_var);
			return IndirectStorageInfo{
				.value_type_index = TypeIndex{0, vt},
				.ir_type = toIrType(vt),
				.value_size_bits = SizeInBits{getTempVarValueSizeBits(temp_var)},
				.is_rvalue_reference = isTempVarRValueReference(temp_var),
				.holds_address_only = true};
		}
	}

	return getIndirectStackInfo(stack_offset);
}

template <class TWriterClass>
typename IrToObjConverter<TWriterClass>::StackSpaceSize IrToObjConverter<TWriterClass>::calculateFunctionStackSpace(std::string_view func_name, typename IrToObjConverter<TWriterClass>::StackVariableScope& var_scope, size_t param_count) {
	StackSpaceSize func_stack_space{};
	current_function_reserved_catch_ref_temp_size_ = 0;
	current_function_reserved_catch_ref_temps_.clear();
	current_function_reserved_catch_obj_padding_size_ = 0;
	current_function_reserved_catch_return_slot_size_ = 0;
	pending_construction_locals_.clear();

	auto it = function_spans.find(func_name);
	if (it == function_spans.end()) {
		return func_stack_space; // No instructions found for this function
	}

	struct VarDecl {
		StringHandle var_name{};	 // Phase 5: StringHandle for efficient storage
		LocalVarId local_id{};	 // Per-function identity of a named local (0 if none)
		SizeInBits size_in_bits;
		size_t alignment{};	// Required alignment of the variable's storage
		bool is_array{};	 // True if this variable is an array (for array-to-pointer decay)
	};
	std::vector<VarDecl> local_vars;

		// Reset numeric temporary storage for this function, retaining capacity.
	temporary_slots_.clear();

		// Pre-scan: detect Windows/MSVC C++ EH needs in this function.
		// Try/catch needs FH3 metadata, and FunctionCleanupLP means the function has
		// destructible locals that require unwind actions even without a local catch.
		// Plain DestructorCall only describes normal in-function scope cleanup and must
		// not force the EH-style prologue on its own, otherwise the emitted prologue can
		// diverge from the writer-side unwind-code selection.
	current_function_has_cpp_eh_ = false;
	for (const auto& instruction : it->second) {
		if (instruction.getOpcode() == IrOpcode::TryBegin ||
			instruction.getOpcode() == IrOpcode::FunctionCleanupLP) {
			current_function_has_cpp_eh_ = true;
			break;
		}
	}

	// Track maximum outgoing call argument space needed
	size_t max_outgoing_arg_bytes = 0;
	uint64_t additional_temporary_storage_bytes = 0;
	auto addTemporaryStorageBytes = [](uint64_t& total, uint64_t bytes) {
		if (bytes > std::numeric_limits<uint64_t>::max() - total) {
			throw InternalError("Temporary storage size calculation overflowed");
		}
		total += bytes;
	};

	for (const auto& instruction : it->second) {
		if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			if (instruction.getOpcode() == IrOpcode::TryBegin && g_enable_exceptions) {
				addTemporaryStorageBytes(additional_temporary_storage_bytes, 16);
			}
			if (instruction.hasTypedPayload()) {
				if (const FunctionCleanupLPOp* cleanup =
					std::any_cast<FunctionCleanupLPOp>(&instruction.getTypedPayload())) {
					if (g_enable_exceptions && !cleanup->cleanup_actions.empty()) {
						addTemporaryStorageBytes(additional_temporary_storage_bytes, 8);
					}
				}
			}
		}
		if (instruction.hasTypedPayload()) {
			if (const ThrowOp* throw_op = std::any_cast<ThrowOp>(&instruction.getTypedPayload());
				throw_op != nullptr && g_enable_exceptions) {
				size_t exception_size = throw_op->size_in_bytes;
				if (const TypeInfo* type_info = tryGetTypeInfo(throw_op->type_index)) {
					if (const StructTypeInfo* struct_info = type_info->getStructInfo();
						struct_info != nullptr && struct_info->sizeInBytes().is_set()) {
						const size_t layout_bytes = toSizeT(struct_info->sizeInBytes());
						if (layout_bytes != 0) {
							exception_size = layout_bytes;
						}
					}
				}
				if (exception_size == 0) {
					throw InternalError("ThrowOp is missing its exception object size");
				}
				if (exception_size > std::numeric_limits<size_t>::max() - 7) {
					throw InternalError("ThrowOp exception size cannot be aligned safely");
				}
				const size_t aligned_exception_size = (exception_size + 7) & ~size_t{7};
				if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
					if (throw_op->type_index.category() == TypeCategory::Struct &&
						throw_op->type_index.is_valid() && !throw_op->value_is_materialized) {
						addTemporaryStorageBytes(additional_temporary_storage_bytes, 8);
					}
				} else {
					addTemporaryStorageBytes(additional_temporary_storage_bytes,
						static_cast<uint64_t>(aligned_exception_size));
					addTemporaryStorageBytes(additional_temporary_storage_bytes, 32);
				}
			}
		}
			// Look for TempVar operands in the instruction
		func_stack_space.shadow_stack_space |=
			(0x20 * (instruction.getOpcode() == IrOpcode::FunctionCall ||
					 instruction.getOpcode() == IrOpcode::ConstructorCall ||
					 instruction.getOpcode() == IrOpcode::IndirectCall ||
					 instruction.getOpcode() == IrOpcode::VirtualCall));

			// Pre-reserve the catch funclet return slot on Windows: the funclet needs
			// a fixed-size slot (16 bytes) above the normal locals so that
			// ensureCatchFuncletReturnSlot does not have to spill below existing locals.
		if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
			if (instruction.getOpcode() == IrOpcode::CatchBegin) {
				current_function_reserved_catch_return_slot_size_ = 16;
			}
		}

			// Track outgoing call argument space for function calls AND constructor calls.
			// Both place overflow arguments at RSP-relative offsets, so we must pre-allocate
			// enough outgoing arg space for the largest call in this function.

			// Lambda: compute outgoing stack bytes for a set of arguments on Linux SysV AMD64.
			// int_slots_start: number of integer register slots already consumed (e.g., 1 for 'this').
		auto computeSysVOutgoingBytes = [this](std::span<const TypedValue> args, size_t int_slots_start) -> size_t {
			size_t int_slots_used = int_slots_start;
			size_t float_slots_used = 0;
			size_t stack_slots = 0;
			constexpr size_t max_int_regs = 6;
			constexpr size_t max_float_regs = 8;
			for (const auto& arg : args) {
				bool arg_is_float = isIrFloatingPointType(arg.effectiveIrType()) && !arg.is_reference() && !arg.pointer_depth.is_pointer();
				const std::optional<SysVAbiValueLayout> aggregate_layout = classifySysVAggregate(arg);
				if (aggregate_layout.has_value()) {
					const size_t integer_register_count = aggregate_layout->integerRegisterCount();
					const size_t sse_register_count = aggregate_layout->sseRegisterCount();
					if (aggregate_layout->isMemory() ||
						int_slots_used + integer_register_count > max_int_regs ||
						float_slots_used + sse_register_count > max_float_regs) {
						stack_slots += static_cast<size_t>((arg.size_in_bits.value + 63) / 64);
					} else {
						int_slots_used += integer_register_count;
						float_slots_used += sse_register_count;
					}
				} else if (arg_is_float) {
					if (float_slots_used < max_float_regs)
						float_slots_used++;
					else
						stack_slots++;
				} else {
					if (int_slots_used < max_int_regs) {
						int_slots_used++;
					} else {
						stack_slots++;
					}
				}
			}
			return stack_slots * 8;
		};

		if (instruction.getOpcode() == IrOpcode::FunctionCall && instruction.hasTypedPayload()) {
			if (const CallOp* call_op = std::any_cast<CallOp>(&instruction.getTypedPayload())) {
				constexpr bool is_coff_format = !std::is_same_v<TWriterClass, ElfFileWriter>;
				size_t outgoing_bytes = 0;

				if (is_coff_format) {
					outgoing_bytes = getWin64CallArgumentAreaSize(call_op->args, call_op->usesReturnSlot() ? 1 : 0);
				} else {
						// Linux SysV AMD64: hidden return param consumes int reg 0 when present.
					size_t int_slots_start = call_op->usesReturnSlot() ? 1 : 0;
					outgoing_bytes = computeSysVOutgoingBytes(call_op->args, int_slots_start);
				}

				if (outgoing_bytes > max_outgoing_arg_bytes) {
					max_outgoing_arg_bytes = outgoing_bytes;
				}
			}
		}

		if (instruction.getOpcode() == IrOpcode::IndirectCall && instruction.hasTypedPayload()) {
			if (const IndirectCallOp* call_op = std::any_cast<IndirectCallOp>(&instruction.getTypedPayload())) {
				constexpr bool is_coff_format = !std::is_same_v<TWriterClass, ElfFileWriter>;
				size_t outgoing_bytes = 0;
				if (is_coff_format) {
					outgoing_bytes = getWin64CallArgumentAreaSize(call_op->arguments, call_op->usesReturnSlot() ? 1 : 0);
				} else {
						// SysV uses a dynamically-sized overflow area. A hidden aggregate return
						// slot shifts the integer-register starting position by one.
					size_t int_slots_start = call_op->usesReturnSlot() ? 1 : 0;
					outgoing_bytes = computeSysVOutgoingBytes(call_op->arguments, int_slots_start);
				}

				if (outgoing_bytes > max_outgoing_arg_bytes) {
					max_outgoing_arg_bytes = outgoing_bytes;
				}
			}
		}

		if (instruction.getOpcode() == IrOpcode::ConstructorCall && instruction.hasTypedPayload()) {
			if (const ConstructorCallOp* ctor_op = std::any_cast<ConstructorCallOp>(&instruction.getTypedPayload())) {
				const TypeInfo* const constructed_type_info = constructorTargetTypeInfo(*ctor_op);
				if (!ctor_op->is_heap_allocated) {
					if (const auto* object_temp = std::get_if<TempVar>(&ctor_op->object)) {
						if (constructed_type_info == nullptr ||
							!constructed_type_info->sizeInBits().is_set()) {
							throw InternalError(
								"ConstructorCallOp stack destination requires a complete constructed type");
						}
						const int object_size_bits = constructed_type_info->sizeInBits().value;
						if (object_size_bits <= 0) {
							throw InternalError(
								"ConstructorCallOp stack destination has a non-positive object size");
						}
						recordTemporarySize(*object_temp, object_size_bits);
					}
				}

				constexpr bool is_coff_format = !std::is_same_v<TWriterClass, ElfFileWriter>;
				size_t outgoing_bytes = 0;

				if (is_coff_format) {
					const auto* record = constructed_type_info != nullptr ? constructed_type_info->getStructInfo() : nullptr;
					outgoing_bytes = getWin64CallArgumentAreaSize(ctor_op->arguments, 1 + NameMangling::usesMsvcMostDerivedConstructorFlag(record));
				} else {
						// Linux SysV: 'this' consumes 1 int register slot
					outgoing_bytes = computeSysVOutgoingBytes(ctor_op->arguments, /*int_slots_start=*/1);
				}

				if (outgoing_bytes > max_outgoing_arg_bytes) {
					max_outgoing_arg_bytes = outgoing_bytes;
				}
			}
		}

		if (instruction.getOpcode() == IrOpcode::VirtualCall && instruction.hasTypedPayload()) {
			if (const VirtualCallOp* call_op = std::any_cast<VirtualCallOp>(&instruction.getTypedPayload())) {
				constexpr bool is_coff_format = !std::is_same_v<TWriterClass, ElfFileWriter>;
				size_t outgoing_bytes = 0;
				if (is_coff_format) {
					outgoing_bytes = getWin64CallArgumentAreaSize(call_op->arguments, call_op->usesReturnSlot() ? 2 : 1);
				} else {
						// SysV: 'this' consumes int slot 0; a hidden return slot shifts it
						// to slot 1 and every explicit argument up by one more.
					const size_t int_slots_start = 1 + (call_op->usesReturnSlot() ? 1 : 0);
					outgoing_bytes = computeSysVOutgoingBytes(call_op->arguments, int_slots_start);
				}
				if (outgoing_bytes > max_outgoing_arg_bytes) {
					max_outgoing_arg_bytes = outgoing_bytes;
				}
			}
		}

		if (instruction.getOpcode() == IrOpcode::InitLocalConstruction) {
			addTemporaryStorageBytes(additional_temporary_storage_bytes, 8);
			pending_construction_locals_.push_back(instruction.getTypedPayload<LocalConstructionOp>().local_id);
		}

		if (instruction.getOpcode() == IrOpcode::VariableDecl) {
			const VariableDeclOp& op = std::any_cast<const VariableDeclOp&>(instruction.getTypedPayload());
			auto size_in_bits = op.size_in_bits;
				// Get variable name (Phase 4: Use helper)
			std::string_view var_name = op.getVarName();
			size_t alignment = std::max<size_t>(op.custom_alignment, 1);
			if (!op.is_reference() && !op.pointer_depth.is_pointer()) {
				TypeIndex type_index = canonicalize_type_alias(op.type_index).resolvedTypeIndex();
				if (op.is_array && op.array_element_type_index.has_value()) {
					type_index = canonicalize_type_alias(*op.array_element_type_index).resolvedTypeIndex();
				}
				const TypeInfo* type_info = tryGetTypeInfo(type_index);
				const StructTypeInfo* struct_info = type_info != nullptr ? type_info->getStructInfo() : nullptr;
				if (struct_info != nullptr) {
					alignment = std::max(alignment, struct_info->alignment);
				} else {
					// get_type_alignment(Struct, size) returns the raw size. Accept it only when it is
					// already a power of two (common for alignas(N) records); skip sizes like 24.
					size_t element_size_bits = op.array_element_size.has_value() ? *op.array_element_size : size_in_bits.value;
					const size_t type_size_bytes = element_size_bits > 0 ? static_cast<size_t>((element_size_bits + 7) / 8) : 1;
					const size_t natural = get_type_alignment(type_index.category(), type_size_bytes);
					if (natural != 0 && (natural & (natural - 1)) == 0) {
						alignment = std::max(alignment, natural);
					}
				}
			}
			if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
				throw InternalError("Local storage requires a nonzero power-of-two alignment");
			}
			func_stack_space.max_local_alignment = std::max(func_stack_space.max_local_alignment, static_cast<uint32_t>(alignment));

			bool is_reference = op.is_reference();
			bool is_array = op.is_array;
			int total_size_bits = size_in_bits.value;
			if (is_reference) {
				if (!op.referenced_value_size_in_bits.is_set() ||
					op.referenced_value_size_in_bits.value <= 0) {
					throw InternalError("VariableDeclOp is missing its referenced value size");
				}
				total_size_bits = 64;
				if (op.initializer.has_value() &&
					(std::holds_alternative<unsigned long long>(op.initializer->value) ||
					 std::holds_alternative<double>(op.initializer->value))) {
					const uint64_t literal_size_bits =
						static_cast<uint64_t>(op.referenced_value_size_in_bits.value);
					const uint64_t literal_size_bytes = ((literal_size_bits + 63) / 64) * 8;
					addTemporaryStorageBytes(additional_temporary_storage_bytes, literal_size_bytes);
				}
			}
			if (is_array && op.array_count.has_value()) {
				uint64_t array_size = op.array_count.value();
				total_size_bits = size_in_bits.value * static_cast<int>(array_size);
			}

			func_stack_space.named_vars_size += (total_size_bits / 8);
				// Phase 5: Store StringHandle directly for efficient variable tracking
			local_vars.push_back(VarDecl{.var_name = StringTable::getOrInternStringHandle(var_name), .local_id = op.local_id,
				.size_in_bits = SizeInBits{total_size_bits}, .alignment = alignment, .is_array = is_array});
		} else {
				// Track TempVars and their sizes from typed payloads or legacy operand format
			bool handled_by_typed_payload = false;
			auto recordTypedValueResult = [this](const TypedValue& value) {
				const auto* temp = std::get_if<TempVar>(&value.value);
				if (temp == nullptr) {
					return false;
				}
				const int storage_size_bits = value.storage == ValueStorage::ContainsAddress
					? POINTER_SIZE_BITS
					: value.size_in_bits.value;
				recordTemporarySize(*temp, storage_size_bits);
				return true;
			};

				// For typed payload instructions, try common payload types
			if (instruction.hasTypedPayload()) {
				if (const CatchBeginOp* catch_op = std::any_cast<CatchBeginOp>(&instruction.getTypedPayload())) {
					if (catch_op->exception_temp.var_number != 0) {
						if (catch_op->is_reference() || catch_op->is_rvalue_reference()) {
							if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
								size_t catch_temp_number = catch_op->exception_temp.var_number;

								bool already_reserved = false;
								for (size_t existing : current_function_reserved_catch_ref_temps_) {
									if (existing == catch_temp_number) {
										already_reserved = true;
										break;
									}
								}
								if (!already_reserved) {
									current_function_reserved_catch_ref_temps_.push_back(catch_temp_number);
									current_function_reserved_catch_ref_temp_size_ += 8;
								}
							}
							recordTemporarySize(catch_op->exception_temp, POINTER_SIZE_BITS);
						} else {
							if (!catch_op->exception_size_in_bits.is_set() ||
								catch_op->exception_size_in_bits.value <= 0) {
								throw InternalError("CatchBeginOp is missing its exception object size");
							}
							if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
								if (current_function_reserved_catch_obj_padding_size_ == 0) {
									current_function_reserved_catch_obj_padding_size_ = 8;
								}
							}
							recordTemporarySize(catch_op->exception_temp, catch_op->exception_size_in_bits.value);
						}
						handled_by_typed_payload = true;
					}
				}

				// Try BinaryOp (arithmetic, comparisons, logic)
				if (const BinaryOp* bin_op = std::any_cast<BinaryOp>(&instruction.getTypedPayload())) {
					if (std::holds_alternative<TempVar>(bin_op->result)) {
						auto temp_var = std::get<TempVar>(bin_op->result);
						// For comparison operations, result is always bool (8 bits)
						// For arithmetic/logical operations, result size matches operand size
						auto opcode = instruction.getOpcode();
						bool is_comparison = (opcode == IrOpcode::Equal || opcode == IrOpcode::NotEqual ||
											  opcode == IrOpcode::LessThan || opcode == IrOpcode::LessEqual ||
											  opcode == IrOpcode::GreaterThan || opcode == IrOpcode::GreaterEqual ||
											  opcode == IrOpcode::UnsignedLessThan || opcode == IrOpcode::UnsignedLessEqual ||
											  opcode == IrOpcode::UnsignedGreaterThan || opcode == IrOpcode::UnsignedGreaterEqual ||
											  opcode == IrOpcode::FloatEqual || opcode == IrOpcode::FloatNotEqual ||
											  opcode == IrOpcode::FloatLessThan || opcode == IrOpcode::FloatLessEqual ||
											  opcode == IrOpcode::FloatGreaterThan || opcode == IrOpcode::FloatGreaterEqual);
						int result_size = is_comparison ? 8 : bin_op->lhs.size_in_bits.value;
						recordTemporarySize(temp_var, result_size);
						handled_by_typed_payload = true;
					}
				}
				// Try UnaryOp (logical not, bitwise not, negate)
				else if (const UnaryOp* unary_op = std::any_cast<UnaryOp>(&instruction.getTypedPayload())) {
					// For logical not, result is always bool (8 bits)
					// For bitwise not and negate, result size matches operand size
					const int result_size = instruction.getOpcode() == IrOpcode::LogicalNot
						? 8
						: unary_op->value.size_in_bits.value;
					recordTemporarySize(unary_op->result, result_size);
					handled_by_typed_payload = true;
				}
				// Try CallOp (function calls)
				else if (const CallOp* call_op = std::any_cast<CallOp>(&instruction.getTypedPayload())) {
					if (!call_op->returnsValuelessVoid() && !call_op->result_destination.has_value() &&
						!call_op->result_to_hidden_return_slot) {
						recordTemporarySize(call_op->result, call_op->return_size_in_bits.value);
					}
					handled_by_typed_payload = true;
				}
				else if (const ConversionOp* conversion_op =
					std::any_cast<ConversionOp>(&instruction.getTypedPayload())) {
					recordTemporarySize(conversion_op->result, conversion_op->to_size);
					handled_by_typed_payload = true;
				}
				else if (const TypeConversionOp* type_conversion =
					std::any_cast<TypeConversionOp>(&instruction.getTypedPayload())) {
					recordTemporarySize(type_conversion->result, type_conversion->to_size_in_bits.value);
					handled_by_typed_payload = true;
				}
				else if (const StackAllocOp* stack_allocation = std::any_cast<StackAllocOp>(&instruction.getTypedPayload())) {
					if (const auto* temp = std::get_if<TempVar>(&stack_allocation->result)) {
						recordTemporarySize(*temp, stack_allocation->size_in_bits.value);
						temporarySlot(*temp).is_stack_allocated_object = true;
					} else {
						throw InternalError("StackAlloc requires numeric temporary storage");
					}
					handled_by_typed_payload = true;
				}
				// Try IndirectCallOp (function pointer calls)
				else if (const IndirectCallOp* indirect_call_op = std::any_cast<IndirectCallOp>(&instruction.getTypedPayload())) {
					if (indirect_call_op->result_destination.has_value() || indirect_call_op->result_to_hidden_return_slot) {
						// The caller object owns the return storage.
					} else if (indirect_call_op->return_size_in_bits.value > 0) {
						recordTemporarySize(indirect_call_op->result, indirect_call_op->return_size_in_bits.value);
					} else if (indirect_call_op->returnType() != TypeCategory::Void) {
						throw InternalError("IndirectCallOp is missing its return storage size");
					}
					handled_by_typed_payload = true;
				}
				// Try VirtualCallOp (vtable-dispatched calls)
				else if (const VirtualCallOp* virtual_call_op = std::any_cast<VirtualCallOp>(&instruction.getTypedPayload())) {
					const bool returns_valueless_void =
						virtual_call_op->result.effectiveIrType() == IrType::Void &&
						!virtual_call_op->returns_reference &&
						!virtual_call_op->result.pointer_depth.is_pointer();
					if (!returns_valueless_void && !virtual_call_op->result_destination.has_value() &&
						!virtual_call_op->result_to_hidden_return_slot) {
						recordTypedValueResult(virtual_call_op->result);
					}
					handled_by_typed_payload = true;
				}
				// Try ArrayAccessOp (array element load)
				else if (const ArrayAccessOp* array_op = std::any_cast<ArrayAccessOp>(&instruction.getTypedPayload())) {
					recordTemporarySize(array_op->result, array_op->element_size_in_bits);
					handled_by_typed_payload = true;
				}
				// Try ArrayElementAddressOp (get address of array element)
				else if (const ArrayElementAddressOp* addr_op = std::any_cast<ArrayElementAddressOp>(&instruction.getTypedPayload())) {
					recordTemporarySize(addr_op->result, 64); // Pointer is always 64-bit
					handled_by_typed_payload = true;
				}
				else if (const ComputeAddressOp* address_op = std::any_cast<ComputeAddressOp>(&instruction.getTypedPayload())) {
					recordTemporarySize(address_op->result, POINTER_SIZE_BITS);
					handled_by_typed_payload = true;
				}
				else if (const VirtualBaseAdjustOp* adjustment =
					std::any_cast<VirtualBaseAdjustOp>(&instruction.getTypedPayload())) {
					recordTemporarySize(adjustment->result, POINTER_SIZE_BITS);
					handled_by_typed_payload = true;
				}
				// Try DereferenceOp (for dereferencing pointers/references)
				else if (const DereferenceOp* deref_op = std::any_cast<DereferenceOp>(&instruction.getTypedPayload())) {
					// Determine size based on pointer depth: if depth > 1, result is a pointer (64 bits)
					int result_size = (deref_op->pointer.pointer_depth.value > 1) ? 64 : deref_op->pointer.size_in_bits.value;
					recordTemporarySize(deref_op->result, result_size);
					handled_by_typed_payload = true;
				}
				// Try AssignmentOp (for materializing literals to temporaries)
				else if (const AssignmentOp* assign_op = std::any_cast<AssignmentOp>(&instruction.getTypedPayload())) {
					// Track the LHS TempVar if it's a TempVar
					if (const auto* temp_var_ptr = std::get_if<TempVar>(&assign_op->lhs.value)) {
						auto temp_var = *temp_var_ptr;
						recordTemporarySize(temp_var, assign_op->lhs.size_in_bits.value);
						handled_by_typed_payload = true;
					}
				}
				// Try AddressOfOp (for taking address of temporaries)
				else if (const AddressOfOp* addr_of_op = std::any_cast<AddressOfOp>(&instruction.getTypedPayload())) {
					recordTemporarySize(addr_of_op->result, 64); // Pointer is always 64-bit
					handled_by_typed_payload = true;
				}
					// Try AddressOfMemberOp (for taking address of struct members)
				else if (const AddressOfMemberOp* addr_member_op = std::any_cast<AddressOfMemberOp>(&instruction.getTypedPayload())) {
					recordTemporarySize(addr_member_op->result, 64); // Pointer is always 64-bit
					handled_by_typed_payload = true;
				}
					// Try GlobalLoadOp (for loading global variables)
				else if (const GlobalLoadOp* global_load_op = std::any_cast<GlobalLoadOp>(&instruction.getTypedPayload())) {
					handled_by_typed_payload = recordTypedValueResult(global_load_op->result);
				}
				// Try MemberLoadOp (member access — e.g. %2 = member_access bool8 %obj.flag)
				else if (const MemberLoadOp* member_load_op = std::any_cast<MemberLoadOp>(&instruction.getTypedPayload())) {
					handled_by_typed_payload = recordTypedValueResult(member_load_op->result);
				}
				else if (const StringLiteralOp* string_literal = std::any_cast<StringLiteralOp>(&instruction.getTypedPayload())) {
					const auto* temp = std::get_if<TempVar>(&string_literal->result);
					if (temp == nullptr) {
						throw InternalError("StringLiteralOp requires numeric temporary storage");
					}
					recordTemporarySize(*temp, POINTER_SIZE_BITS);
					handled_by_typed_payload = true;
				}
				else if (const FunctionAddressOp* function_address =
					std::any_cast<FunctionAddressOp>(&instruction.getTypedPayload())) {
					handled_by_typed_payload = recordTypedValueResult(function_address->result);
				}
				else if (const HeapAllocOp* heap_allocation =
					std::any_cast<HeapAllocOp>(&instruction.getTypedPayload())) {
					recordTemporarySize(heap_allocation->result, POINTER_SIZE_BITS);
					handled_by_typed_payload = true;
				}
				else if (const HeapAllocArrayOp* array_allocation =
					std::any_cast<HeapAllocArrayOp>(&instruction.getTypedPayload())) {
					recordTemporarySize(array_allocation->result, POINTER_SIZE_BITS);
					handled_by_typed_payload = true;
				}
				else if (const PlacementNewOp* placement_allocation =
					std::any_cast<PlacementNewOp>(&instruction.getTypedPayload())) {
					recordTemporarySize(placement_allocation->result, POINTER_SIZE_BITS);
					handled_by_typed_payload = true;
				}
				else if (const TypeidOp* typeid_op = std::any_cast<TypeidOp>(&instruction.getTypedPayload())) {
					recordTemporarySize(typeid_op->result, POINTER_SIZE_BITS);
					handled_by_typed_payload = true;
				}
				else if (const DynamicCastOp* dynamic_cast_op = std::any_cast<DynamicCastOp>(&instruction.getTypedPayload())) {
					recordTemporarySize(dynamic_cast_op->result, POINTER_SIZE_BITS);
					handled_by_typed_payload = true;
				}
				else if (const ReturnOp* return_op = std::any_cast<ReturnOp>(&instruction.getTypedPayload())) {
					if (return_op->return_value.has_value()) {
						if (const auto* temp = std::get_if<TempVar>(&return_op->return_value.value())) {
							const int storage_size_bits = return_op->return_storage == ValueStorage::ContainsAddress
								? POINTER_SIZE_BITS
								: return_op->return_size;
							recordTemporarySize(*temp, storage_size_bits);
						}
					}
					handled_by_typed_payload = true;
				}
				else if (const SehExceptionIntrinsicOp* intrinsic =
					std::any_cast<SehExceptionIntrinsicOp>(&instruction.getTypedPayload())) {
					const int result_size = instruction.getOpcode() == IrOpcode::SehGetExceptionInfo ? POINTER_SIZE_BITS : 32;
					recordTemporarySize(intrinsic->result, result_size);
					handled_by_typed_payload = true;
				}
				else if (const SehSaveExceptionCodeOp* save =
					std::any_cast<SehSaveExceptionCodeOp>(&instruction.getTypedPayload())) {
					recordTemporarySize(save->saved_var, 32);
					handled_by_typed_payload = true;
				}
				else if (const SehGetExceptionCodeBodyOp* code =
					std::any_cast<SehGetExceptionCodeBodyOp>(&instruction.getTypedPayload())) {
					recordTemporarySize(code->result, 32);
					handled_by_typed_payload = true;
				}
				else if (const SehAbnormalTerminationOp* termination =
					std::any_cast<SehAbnormalTerminationOp>(&instruction.getTypedPayload())) {
					recordTemporarySize(termination->result, 32);
					handled_by_typed_payload = true;
				}
				// Add more payload types here as they produce TempVars

			}

			// Fallback: Track TempVars from legacy operand format
			// Most arithmetic/logic instructions have format: [result_var, type, size, ...]
			// where operand 0 is result, operand 1 is type, operand 2 is size
			if (!instruction.hasTypedPayload() && !handled_by_typed_payload &&
				instruction.getOperandCount() >= 3 &&
				instruction.isOperandType<TempVar>(0) &&
				instruction.isOperandType<int>(2)) {
				auto temp_var = instruction.getOperandAs<TempVar>(0);
				int size_in_bits = instruction.getOperandAs<int>(2);
				recordTemporarySize(temp_var, size_in_bits);
			}
		}
	}

	// TempVars are now allocated dynamically via formula, not pre-allocated

	// Start stack allocation AFTER parameter home space
	// Windows x64 ABI: first 4 parameters get home space at [rbp-8], [rbp-16], [rbp-24], [rbp-32]
	// Additional parameters are passed on the stack at positive RBP offsets
	// Local variables start AFTER the parameter home space
	int param_home_space = std::max(static_cast<int>(param_count), 4) * 8;  // At least 32 bytes for register parameters
	// For C++ EH functions, reserve [rbp-8] for the FH3 unwind help state variable.
	// Shift parameter home space down by 8 bytes so it starts at [rbp-16].
	int eh_state_reserve = (current_function_has_cpp_eh_ && !std::is_same_v<TWriterClass, ElfFileWriter>) ? 8 : 0;
	func_stack_space.home_region_bytes = static_cast<uint32_t>(param_home_space + eh_state_reserve);
	int_fast32_t stack_offset = -(param_home_space + eh_state_reserve);

	for (const VarDecl& local_var : local_vars) {
		// Layout offsets are multiples of the object's required alignment relative to RBP.
		// Absolute address alignment is enforced at access time via (RBP & -align) + offset when
		// max_local_alignment exceeds the ABI's 16-byte incoming frame guarantee.
		const int_fast32_t slot_alignment = static_cast<int_fast32_t>(std::max<size_t>(local_var.alignment, 8));
		stack_offset = (stack_offset - slot_alignment + 1) & ~(slot_alignment - 1);
		stack_offset -= local_var.size_in_bits.value / 8;
		stack_offset &= ~(static_cast<int_fast32_t>(local_var.alignment) - 1);

		if (local_var.local_id.value != 0) {
			// Named local: resolve through the numeric frame table. The id is
			// per-function and dense, so a declaration that shares a spelling
			// with a parameter or an outer local cannot collide here.
			if (var_scope.local_slots_by_id.size() < local_var.local_id.value) {
				var_scope.local_slots_by_id.resize(local_var.local_id.value);
			}
			var_scope.local_slots_by_id[local_var.local_id.value - 1] =
				VariableInfo{static_cast<int>(stack_offset), local_var.size_in_bits, local_var.is_array};
		} else {
			auto existing = var_scope.variables.find(local_var.var_name);
			if (existing != var_scope.variables.end()) {
				// Two non-local declarations in one function resolved to the same
				// frame name. They are distinct objects, so one frame slot cannot
				// hold both.
				throw InternalError("Two local declarations in one function share the frame name '" +
									std::string(StringTable::getStringView(local_var.var_name)) + "'");
			}
			var_scope.variables.insert_or_assign(local_var.var_name, VariableInfo{static_cast<int>(stack_offset), local_var.size_in_bits, local_var.is_array});
		}
	}

	if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
		if (current_function_reserved_catch_ref_temp_size_ != 0) {
			stack_offset -= static_cast<int_fast32_t>(current_function_reserved_catch_ref_temp_size_);
		}
		if (current_function_reserved_catch_obj_padding_size_ != 0) {
			stack_offset -= static_cast<int_fast32_t>(current_function_reserved_catch_obj_padding_size_);
		}
		if (current_function_reserved_catch_return_slot_size_ != 0) {
			stack_offset -= static_cast<int_fast32_t>(current_function_reserved_catch_return_slot_size_);
		}
	}

	// Include every recorded slot, rounded to the target's eight-byte stack unit.
	uint64_t temp_var_space = 0;
	for (const TemporarySlot& slot : temporary_slots_) {
		const uint64_t slot_size_bytes = (static_cast<uint64_t>(slot.size_bits) + 63) / 64 * 8;
		addTemporaryStorageBytes(temp_var_space, slot_size_bytes);
	}
	addTemporaryStorageBytes(temp_var_space, 8);
	addTemporaryStorageBytes(temp_var_space, current_function_reserved_catch_obj_padding_size_);
	addTemporaryStorageBytes(temp_var_space, current_function_reserved_catch_return_slot_size_);
	addTemporaryStorageBytes(temp_var_space, additional_temporary_storage_bytes);
	if (temp_var_space > INT_MAX) {
		throw InternalError("Temporary storage exceeds the target stack displacement range");
	}

	// Calculate total stack space needed
	func_stack_space.temp_vars_size = static_cast<uint32_t>(temp_var_space);  // TempVar space (added to total separately)
	func_stack_space.named_vars_size = -stack_offset;  // Just named variables space
	func_stack_space.outgoing_args_space = static_cast<uint32_t>(max_outgoing_arg_bytes);  // Outgoing call argument space
	// Slack is added only to SUB RSP (not to named_vars_size): inflating named_vars_size shifts
	// temp offsets deeper by the same amount and leaves no margin for dynamic RBP realignment.
	if (func_stack_space.max_local_alignment > 16) {
		func_stack_space.alignment_slack_bytes = func_stack_space.max_local_alignment - 1;
	}

	return func_stack_space;
}

template <class TWriterClass>
int IrToObjConverter<TWriterClass>::allocateStackSlotForTempVar(int32_t index, int size_in_bits) {
	static_cast<void>(size_in_bits);
	return allocateStackSlotForTempVar(index);
}

template <class TWriterClass>
int IrToObjConverter<TWriterClass>::allocateStackSlotForTempVar(int32_t index) {
	TempVar tempVar(index);
	return getStackOffsetFromTempVar(tempVar);
}

template <class TWriterClass>
typename IrToObjConverter<TWriterClass>::TemporarySlot& IrToObjConverter<TWriterClass>::temporarySlot(TempVar temp) {
	if (temp.var_number == 0) {
		throw InternalError("Invalid temporary storage identity");
	}
	if (temp.var_number > temporary_slots_.size()) {
		temporary_slots_.resize(temp.var_number);
	}
	return temporary_slots_[temp.var_number - 1];
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::isStackAllocatedObject(TempVar temp) const {
	return temp.var_number != 0 && temp.var_number <= temporary_slots_.size() && temporary_slots_[temp.var_number - 1].is_stack_allocated_object;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::recordTemporarySize(TempVar temp, int size_bits) {
	if (size_bits <= 0) {
		throw InternalError(std::string("Temporary storage requires a positive IR size for temporary ") +
			std::to_string(temp.var_number) + " (received " + std::to_string(size_bits) + " bits)");
	}
	TemporarySlot& slot = temporarySlot(temp);
	slot.size_bits = std::max(slot.size_bits, static_cast<uint32_t>(size_bits));
}

template <class TWriterClass>
int32_t IrToObjConverter<TWriterClass>::getStackOffsetFromTempVar(TempVar tempVar, int size_in_bits) {
	static_cast<void>(size_in_bits);
	return getStackOffsetFromTempVar(tempVar);
}

template <class TWriterClass>
int32_t IrToObjConverter<TWriterClass>::getStackOffsetFromTempVar(TempVar tempVar) {
	TemporarySlot& slot = temporarySlot(tempVar);
	const int actual_size_bits = slot.size_bits;
	const int64_t size_bytes = (static_cast<int64_t>(actual_size_bits) + 63) / 64 * 8;
	if (actual_size_bits <= 0 || variable_scopes.empty()) {
		throw InternalError("Temporary producer is missing its recorded storage size");
	}
	if (slot.offset != INT_MIN) {
		return slot.offset;
	}
	const int64_t next_offset = static_cast<int64_t>(next_temp_var_offset_) + size_bytes;
	const int64_t frame_bytes = current_function_named_vars_size_ + next_offset;
	if (frame_bytes > INT_MAX) {
		throw InternalError("Temporary storage exceeds the target stack displacement range");
	}
	next_temp_var_offset_ = static_cast<int32_t>(next_offset);
	slot.offset = -static_cast<int32_t>(frame_bytes);
	variable_scopes.back().scope_stack_space = std::min(variable_scopes.back().scope_stack_space, slot.offset);
	return slot.offset;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::patchWindowsStackProbe(uint32_t frame_size) {
	if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
		if (frame_size >= 4096) {
			patchWindowsStackProbePrefix(textSectionData, windows_stack_probe_offset_, frame_size);
			// Use a symbol relocation rather than a unified-text displacement: the
			// caller can be moved into its own COMDAT section during finalization.
			writer.add_relocation(windows_stack_probe_offset_ + 7, kWindowsStackProbeSymbol);
			++windows_stack_probe_count_;
		}
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitWindowsStackProbeHelper() {
	if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
		if (windows_stack_probe_count_ == 0) {
			return;
		}
		// Emit after all ordinary function ranges have been finalized. This leaf
		// helper does not modify RSP or nonvolatile registers, so Windows unwinds
		// it through its return address without a separate unwind record.
		writer.add_static_text_symbol(kWindowsStackProbeSymbol, static_cast<uint32_t>(textSectionData.size()));
		emitMovRegReg(X64Register::R10, X64Register::RSP);
		emitAddImmToReg(textSectionData, X64Register::R10, 8); // Account for CALL's return address.
		emitOpcodeExtInstruction(0xF7, X64OpcodeExtension::NEG, X64Register::R11, 64);
		emitAddRegs(textSectionData, X64Register::R11, X64Register::R10);
		const size_t loop_start = textSectionData.size();
		emitAddImmToReg(textSectionData, X64Register::R10, -4096);
		emitCmpRegReg(X64Register::R10, X64Register::R11);
		emitJumpIfBelow(5); // Skip the page read and backward jump to read the target.
		emitCmpRegWithMem(X64Register::RAX, X64Register::R10);
		const int64_t loop_offset = static_cast<int64_t>(loop_start) - static_cast<int64_t>(textSectionData.size()) - 2;
		assert(loop_offset >= -128 && loop_offset <= 127);
		emitJumpUnconditional(static_cast<int8_t>(loop_offset));
		emitCmpRegWithMem(X64Register::RAX, X64Register::R11);
		emitRet();
	}
}

template <class TWriterClass>
SizeInBits IrToObjConverter<TWriterClass>::getStackVariableLoadSizeBits(VariableKey variable_key) const {
	const VariableInfo* info = findVariableInfo(variable_key);
	if (info != nullptr && info->offset != INT_MIN && info->size_in_bits.value > 0) {
		return info->size_in_bits;
	}
	throw InternalError("Named stack variable is missing a recorded size");
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::flushAllDirtyRegisters() {
	regAlloc.flushAllDirtyRegisters([this](X64Register reg, int32_t stackVariableOffset, int size_in_bits) {
				// Always flush dirty registers to stack, regardless of offset alignment.
				// This fixes the register flush bug where non-8-byte-aligned offsets
				// (from structured bindings) would cause getTempVarFromOffset to return
				// nullopt, preventing the register from being flushed.

				// Note: stackVariableOffset should be within allocated space (scope_stack_space <= stackVariableOffset <= 0)
				// However, during code generation, constructors may create additional TempVars beyond pre-calculated space.
				// Extend scope_stack_space dynamically if needed.
		if (stackVariableOffset < variable_scopes.back().scope_stack_space) {
			variable_scopes.back().scope_stack_space = stackVariableOffset;
		}
		assert(variable_scopes.back().scope_stack_space <= stackVariableOffset && stackVariableOffset <= 0);

				// Store the computed result from register to stack using size-appropriate MOV
		emitMovToFrameSized(
			SizedRegister{reg, 64, false},  // source: 64-bit register
			SizedStackSlot{stackVariableOffset, size_in_bits, false}	 // dest: sized stack slot
		);
	});
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovToFrameBySize(X64Register sourceRegister, int32_t offset, int size_in_bits) {
	if (frameOffsetUsesCanonicalTop(offset)) {
		X64Register scratch = emitScratchCanonicalFrameTop(sourceRegister);
		auto opcodes = generateMovToMemory(sourceRegister, scratch, offset, size_in_bits);
		textSectionData.insert(textSectionData.end(), opcodes.op_codes.begin(), opcodes.op_codes.begin() + opcodes.size_in_bytes);
		return;
	}
	if (!frameOffsetNeedsAbsoluteAlign(offset)) {
		auto opcodes = generateMovToFrameBySize(sourceRegister, offset, size_in_bits);
		textSectionData.insert(textSectionData.end(), opcodes.op_codes.begin(), opcodes.op_codes.begin() + opcodes.size_in_bytes);
		return;
	}
	X64Register scratch = emitScratchAlignedFrameBase(sourceRegister);
	auto opcodes = generateMovToMemory(sourceRegister, scratch, offset, size_in_bits);
	textSectionData.insert(textSectionData.end(), opcodes.op_codes.begin(), opcodes.op_codes.begin() + opcodes.size_in_bytes);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovToFrameSized(SizedRegister source, SizedStackSlot dest) {
	bool is_xmm_source = static_cast<uint8_t>(source.reg) >= 16;
	if (frameOffsetUsesCanonicalTop(dest.offset)) {
		if (is_xmm_source) {
			X64Register scratch = emitScratchCanonicalFrameTop(X64Register::RAX);
			auto opcodes = generateFloatMovToMemory(source.reg, scratch, dest.offset, dest.size_in_bits == SizeInBits{32});
			textSectionData.insert(textSectionData.end(), opcodes.op_codes.begin(), opcodes.op_codes.begin() + opcodes.size_in_bytes);
			return;
		}
		int size_bits = dest.size_in_bits.value;
		if (size_bits != 8 && size_bits != 16 && size_bits != 32 && size_bits != 64) {
			size_bits = size_bits <= 8 ? 8 : size_bits <= 16 ? 16 : size_bits <= 32 ? 32 : 64;
		}
		emitMovToFrameBySize(source.reg, dest.offset, size_bits);
		return;
	}
	if (!frameOffsetNeedsAbsoluteAlign(dest.offset)) {
		OpCodeWithSize opcodes;
		if (dest.size_in_bits == SizeInBits{64}) {
			opcodes = is_xmm_source ? generateFloatMovToFrame(source.reg, dest.offset, false)
									: generatePtrMovToFrame(source.reg, dest.offset);
		} else if (dest.size_in_bits == SizeInBits{32}) {
			opcodes = is_xmm_source ? generateFloatMovToFrame(source.reg, dest.offset, true)
									: generateMovToFrame32(source.reg, dest.offset);
		} else if (dest.size_in_bits == SizeInBits{16}) {
			opcodes = generateMovToFrame16(source.reg, dest.offset);
		} else if (dest.size_in_bits == SizeInBits{8}) {
			opcodes = generateMovToFrame8(source.reg, dest.offset);
		} else if (dest.size_in_bits.value <= 8) {
			opcodes = generateMovToFrame8(source.reg, dest.offset);
		} else if (dest.size_in_bits.value <= 16) {
			opcodes = generateMovToFrame16(source.reg, dest.offset);
		} else if (dest.size_in_bits.value <= 32) {
			opcodes = generateMovToFrame32(source.reg, dest.offset);
		} else if (is_xmm_source) {
			opcodes = generateFloatMovToFrame(source.reg, dest.offset, false);
		} else {
			opcodes = generatePtrMovToFrame(source.reg, dest.offset);
		}
		if (opcodes.size_in_bytes > 0 && opcodes.size_in_bytes <= MAX_MOV_INSTRUCTION_SIZE) {
			textSectionData.insert(textSectionData.end(), opcodes.op_codes.begin(), opcodes.op_codes.begin() + opcodes.size_in_bytes);
		}
		return;
	}
	if (is_xmm_source) {
		X64Register scratch = emitScratchAlignedFrameBase(X64Register::RAX);
		auto opcodes = generateFloatMovToMemory(source.reg, scratch, dest.offset, dest.size_in_bits == SizeInBits{32});
		textSectionData.insert(textSectionData.end(), opcodes.op_codes.begin(), opcodes.op_codes.begin() + opcodes.size_in_bytes);
		return;
	}
	int size_bits = dest.size_in_bits.value;
	if (size_bits != 8 && size_bits != 16 && size_bits != 32 && size_bits != 64) {
		size_bits = size_bits <= 8 ? 8 : size_bits <= 16 ? 16 : size_bits <= 32 ? 32 : 64;
	}
	emitMovToFrameBySize(source.reg, dest.offset, size_bits);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovFromFrameBySize(X64Register destinationRegister, int32_t offset, int size_in_bits) {
	if (frameOffsetUsesCanonicalTop(offset)) {
		emitMaterializeCanonicalFrameTop(destinationRegister);
		const int size_bytes = size_in_bits <= 8 ? 1 : size_in_bits <= 16 ? 2 : size_in_bits <= 32 ? 4 : 8;
		emitMovFromMemory(destinationRegister, destinationRegister, offset, static_cast<size_t>(size_bytes));
		return;
	}
	if (!frameOffsetNeedsAbsoluteAlign(offset)) {
		auto opcodes = generateMovFromFrameBySize(destinationRegister, offset, size_in_bits);
		textSectionData.insert(textSectionData.end(), opcodes.op_codes.begin(), opcodes.op_codes.begin() + opcodes.size_in_bytes);
		return;
	}
	emitMaterializeAlignedFrameBase(destinationRegister);
	const int size_bytes = size_in_bits <= 8 ? 1 : size_in_bits <= 16 ? 2 : size_in_bits <= 32 ? 4 : 8;
	emitMovFromMemory(destinationRegister, destinationRegister, offset, static_cast<size_t>(size_bytes));
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitFrameMemoryCopy(FrameMemoryLocation source, FrameMemoryLocation destination, SizeInBytes size) {
	if (!size.is_positive()) {
		throw InternalError("Aggregate copy requires a positive object size");
	}

	X64Register source_address = X64Register::Count;
	if (source.storage == FrameMemoryStorage::Indirect) {
		source_address = allocateRegisterWithSpilling();
		emitMovFromFrame(source_address, source.frame_offset);
	}

	X64Register destination_address = X64Register::Count;
	if (destination.storage == FrameMemoryStorage::Indirect) {
		destination_address = allocateRegisterWithSpilling();
		emitMovFromFrame(destination_address, destination.frame_offset);
	}

	X64Register copy_register = allocateRegisterWithSpilling();
	for (int byte_offset = 0; byte_offset < size.value;) {
		const SizeInBytes remaining{size.value - byte_offset};
		const SizeInBytes chunk_size{
			remaining.value >= 8 ? 8 : remaining.value >= 4 ? 4 : remaining.value >= 2 ? 2 : 1};
		const SizeInBits chunk_size_bits = toBits(chunk_size);

		if (source.storage == FrameMemoryStorage::Indirect) {
			emitMovFromMemory(copy_register, source_address, source.displacement + byte_offset, chunk_size.value);
		} else {
			emitMovFromFrameSized(
				SizedRegister{copy_register, 64, false},
				SizedStackSlot{source.frame_offset + source.displacement + byte_offset, chunk_size_bits.value, false});
		}

		if (destination.storage == FrameMemoryStorage::Indirect) {
			emitStoreToMemory(textSectionData, copy_register, destination_address,
							  destination.displacement + byte_offset, chunk_size.value);
		} else {
			emitMovToFrameSized(
				SizedRegister{copy_register, 64, false},
				SizedStackSlot{destination.frame_offset + destination.displacement + byte_offset, chunk_size_bits.value, false});
		}

		byte_offset += chunk_size.value;
	}

	regAlloc.release(copy_register);
	if (destination_address != X64Register::Count) {
		regAlloc.release(destination_address);
	}
	if (source_address != X64Register::Count) {
		regAlloc.release(source_address);
	}
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::frameOffsetNeedsAbsoluteAlign(int32_t offset) const {
	// Parent bodies that and RBP already have absolutely aligned local addresses.
	// Funclets that keep the pre-and top, and non-realigning frames, use (RBP & -align).
	// Catch-obj / catch-return slots stay on the pre-and top (CRT FrameReg=0 math) and
	// must never be redirected through (RBP & -align).
	if (canonical_top_frame_offsets_.contains(offset) || frameOffsetUsesCanonicalTop(offset) ||
		current_function_frame_align_ <= 16) {
		return false;
	}
	if (current_function_realigns_rbp_ && !funclet_keeps_unaligned_rbp_) {
		return false;
	}
	return offset < -static_cast<int32_t>(current_function_home_region_bytes_);
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::frameOffsetUsesCanonicalTop(int32_t offset) const {
	// Only the and'd parent body needs RSP+total_stack for pre-and slots. Funclets that
	// rebuild the unaligned top into RBP can use plain [rbp+disp] for those slots.
	// Stack args (offset>=0), Win64 param/EH homes, and registered catch objs stay at the
	// pre-and top so and rbp cannot relocate them into saved frame data.
	if (!current_function_realigns_rbp_ || funclet_keeps_unaligned_rbp_) {
		return false;
	}
	if (offset >= -static_cast<int32_t>(current_function_home_region_bytes_)) {
		return true;
	}
	return canonical_top_frame_offsets_.contains(offset);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::registerCanonicalTopFrameOffset(int32_t offset) {
	canonical_top_frame_offsets_.insert(offset);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMaterializeAlignedFrameBase(X64Register dest) {
	emitMovRegReg(dest, X64Register::RBP);
	emitAndImm64(dest, static_cast<uint64_t>(0) - static_cast<uint64_t>(current_function_frame_align_));
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMaterializeCanonicalFrameTop(X64Register dest) {
	// Pre-and frame top = RSP + total_stack (patched at function end).
	canonical_frame_top_lea_patches_.push_back(emitLeaFromRSPDisp32Placeholder(dest));
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovDwordImmToFrame(int32_t offset, uint32_t imm32) {
	if (frameOffsetUsesCanonicalTop(offset)) {
		emitMovDwordPtrImmToRegOffset(emitScratchCanonicalFrameTop(X64Register::RAX), offset, imm32);
		return;
	}
	if (!frameOffsetNeedsAbsoluteAlign(offset)) {
		emitMovDwordPtrImmToRegOffset(X64Register::RBP, offset, imm32);
		return;
	}
	emitMovDwordPtrImmToRegOffset(emitScratchAlignedFrameBase(X64Register::RAX), offset, imm32);
}

template <class TWriterClass>
X64Register IrToObjConverter<TWriterClass>::emitScratchAlignedFrameBase(X64Register avoid_reg) {
	// R11 is volatile on both Win64 and SysV and is reserved as a short-lived
	// address scratch so stores do not push/pop and disturb the outgoing arg area.
	X64Register scratch = (avoid_reg == X64Register::R11) ? X64Register::R10 : X64Register::R11;
	emitMaterializeAlignedFrameBase(scratch);
	return scratch;
}

template <class TWriterClass>
X64Register IrToObjConverter<TWriterClass>::emitScratchCanonicalFrameTop(X64Register avoid_reg) {
	X64Register scratch = (avoid_reg == X64Register::R11) ? X64Register::R10 : X64Register::R11;
	emitMaterializeCanonicalFrameTop(scratch);
	return scratch;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovFromFrame(X64Register destinationRegister, int32_t offset) {
	if (frameOffsetUsesCanonicalTop(offset)) {
		emitMaterializeCanonicalFrameTop(destinationRegister);
		emitMovFromMemory(destinationRegister, destinationRegister, offset, 8);
		return;
	}
	if (!frameOffsetNeedsAbsoluteAlign(offset)) {
		auto opcodes = generateMovFromFrameBySize(destinationRegister, offset, 64);
		textSectionData.insert(textSectionData.end(), opcodes.op_codes.begin(), opcodes.op_codes.begin() + opcodes.size_in_bytes);
		return;
	}
	emitMaterializeAlignedFrameBase(destinationRegister);
	emitMovFromMemory(destinationRegister, destinationRegister, offset, 8);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitPtrMovFromFrame(X64Register destinationRegister, int32_t offset) {
	emitMovFromFrame(destinationRegister, offset);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitCmpFrameImm32(int32_t frame_offset, int32_t imm_value) {
	auto emitCmpViaBase = [&](X64Register base) {
		uint8_t base_enc = static_cast<uint8_t>(base);
		if (base_enc >= 8) {
			textSectionData.push_back(0x41); // REX.B
		}
		textSectionData.push_back(0x81);
		textSectionData.push_back(static_cast<uint8_t>(0x80 | (7 << 3) | (base_enc & 0x07)));
		auto disp = std::bit_cast<std::array<uint8_t, 4>>(frame_offset);
		textSectionData.insert(textSectionData.end(), disp.begin(), disp.end());
		auto imm = std::bit_cast<std::array<uint8_t, 4>>(imm_value);
		textSectionData.insert(textSectionData.end(), imm.begin(), imm.end());
	};
	if (frameOffsetUsesCanonicalTop(frame_offset)) {
		emitCmpViaBase(emitScratchCanonicalFrameTop(X64Register::RAX));
		return;
	}
	if (!frameOffsetNeedsAbsoluteAlign(frame_offset)) {
			// CMP dword [rbp+disp32], imm32: 81 BD <disp32> <imm32>
		textSectionData.push_back(0x81);
		textSectionData.push_back(0xBD);	 // ModR/M: mod=10, reg=7(/7=CMP), rm=5(rbp)
		auto disp = std::bit_cast<std::array<uint8_t, 4>>(frame_offset);
		textSectionData.insert(textSectionData.end(), disp.begin(), disp.end());
		auto imm = std::bit_cast<std::array<uint8_t, 4>>(imm_value);
		textSectionData.insert(textSectionData.end(), imm.begin(), imm.end());
		return;
	}
	emitCmpViaBase(emitScratchAlignedFrameBase(X64Register::RAX));
}

template <class TWriterClass>
int32_t IrToObjConverter<TWriterClass>::allocateElfTempStackSlot(int size_bytes) {
	size_bytes = (size_bytes + 7) & ~7;	// 8-byte align
	next_temp_var_offset_ += size_bytes;
	int32_t offset = -(static_cast<int32_t>(current_function_named_vars_size_) + next_temp_var_offset_);
	int32_t end_offset = offset;
	if (!variable_scopes.empty() && end_offset < variable_scopes.back().scope_stack_space) {
		variable_scopes.back().scope_stack_space = end_offset;
	}
	return offset;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovFromFrameSized(SizedRegister dest, SizedStackSlot source) {
	if (frameOffsetUsesCanonicalTop(source.offset)) {
		emitMovFromFrameBySize(dest.reg, source.offset, source.size_in_bits.value);
		return;
	}
	if (!frameOffsetNeedsAbsoluteAlign(source.offset)) {
		OpCodeWithSize opcodes;
		if (source.size_in_bits == SizeInBits{64}) {
			opcodes = generatePtrMovFromFrame(dest.reg, source.offset);
		} else if (source.size_in_bits == SizeInBits{32}) {
			opcodes = source.is_signed ? generateMovsxdFromFrame_32to64(dest.reg, source.offset)
									  : generateMovFromFrame32(dest.reg, source.offset);
		} else if (source.size_in_bits == SizeInBits{16}) {
			opcodes = source.is_signed ? generateMovsxFromFrame_16to64(dest.reg, source.offset)
									  : generateMovzxFromFrame16(dest.reg, source.offset);
		} else {
			opcodes = source.is_signed ? generateMovsxFromFrame_8to64(dest.reg, source.offset)
									  : generateMovzxFromFrame8(dest.reg, source.offset);
		}
		textSectionData.insert(textSectionData.end(), opcodes.op_codes.begin(), opcodes.op_codes.begin() + opcodes.size_in_bytes);
		return;
	}
	emitMaterializeAlignedFrameBase(dest.reg);
	const int size_bytes = (source.size_in_bits.value + 7) / 8;
	emitMovFromMemory(dest.reg, dest.reg, source.offset, static_cast<size_t>(size_bytes <= 0 ? 8 : size_bytes));
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitLeaFromFrame(X64Register destinationRegister, int32_t offset) {
	if (frameOffsetUsesCanonicalTop(offset)) {
		emitMaterializeCanonicalFrameTop(destinationRegister);
		auto opcodes = generateLeaFromBase(destinationRegister, destinationRegister, offset);
		textSectionData.insert(textSectionData.end(), opcodes.op_codes.begin(), opcodes.op_codes.begin() + opcodes.size_in_bytes);
		return;
	}
	if (!frameOffsetNeedsAbsoluteAlign(offset)) {
		auto opcodes = generateLeaFromFrame(destinationRegister, offset);
		textSectionData.insert(textSectionData.end(), opcodes.op_codes.begin(), opcodes.op_codes.begin() + opcodes.size_in_bytes);
		return;
	}
	emitMaterializeAlignedFrameBase(destinationRegister);
	auto opcodes = generateLeaFromBase(destinationRegister, destinationRegister, offset);
	textSectionData.insert(textSectionData.end(), opcodes.op_codes.begin(), opcodes.op_codes.begin() + opcodes.size_in_bytes);
}

template <class TWriterClass>
uint32_t IrToObjConverter<TWriterClass>::emitLeaRipRelative(X64Register destinationRegister) {
		// LEA reg, [RIP + disp32]
	uint8_t dest_enc = static_cast<uint8_t>(destinationRegister);
	textSectionData.push_back(0x48 | (((dest_enc >> 3) & 0x01) << 2)); // REX.W | REX.R branchless
	textSectionData.push_back(0x8D); // LEA opcode

		// ModR/M byte: mod=00 (indirect), reg=destination, r/m=101 ([RIP+disp32])
	uint8_t dest_bits = dest_enc & 0x07;
	textSectionData.push_back(0x05 | (dest_bits << 3)); // ModR/M: [RIP + disp32]

		// Add placeholder for the displacement (will be filled by relocation)
	uint32_t relocation_offset = static_cast<uint32_t>(textSectionData.size());
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);

	return relocation_offset;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovToFrame(X64Register sourceRegister, int32_t offset, int size_in_bits) {
	emitMovToFrameBySize(sourceRegister, offset, size_in_bits);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovqXmmToGpr(X64Register xmm_src, X64Register gpr_dest) {
	uint8_t xmm_val = static_cast<uint8_t>(xmm_src);
	uint8_t gpr_val = static_cast<uint8_t>(gpr_dest);
		// XMM registers are encoded as 16+ in our enum, so subtract 16 to get 0-15 range
	uint8_t xmm_idx = (xmm_val >= 16) ? (xmm_val - 16) : xmm_val;
		// Branchless REX: REX.W=1, REX.R from XMM high bit, REX.B from GPR high bit
	uint8_t rex = 0x48 | ((xmm_idx >> 3) << 2) | (gpr_val >> 3);
	uint8_t xmm_bits = xmm_idx & 0x07;
	uint8_t gpr_bits = gpr_val & 0x07;
	textSectionData.push_back(0x66);
	textSectionData.push_back(rex);
	textSectionData.push_back(0x0F);
	textSectionData.push_back(0x7E);
		// ModR/M: mod=11 (register), reg=xmm, r/m=gpr
	textSectionData.push_back(0xC0 | (xmm_bits << 3) | gpr_bits);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovqGprToXmm(X64Register gpr_src, X64Register xmm_dest) {
	uint8_t gpr_val = static_cast<uint8_t>(gpr_src);
	uint8_t xmm_val = static_cast<uint8_t>(xmm_dest);
		// XMM registers are encoded as 16+ in our enum, so subtract 16 to get 0-15 range
	uint8_t xmm_idx = (xmm_val >= 16) ? (xmm_val - 16) : xmm_val;
		// Branchless REX: REX.W=1, REX.R from XMM high bit, REX.B from GPR high bit
	uint8_t rex = 0x48 | ((xmm_idx >> 3) << 2) | (gpr_val >> 3);
	uint8_t xmm_bits = xmm_idx & 0x07;
	uint8_t gpr_bits = gpr_val & 0x07;
	textSectionData.push_back(0x66);
	textSectionData.push_back(rex);
	textSectionData.push_back(0x0F);
	textSectionData.push_back(0x6E);
		// ModR/M: mod=11 (register), reg=xmm, r/m=gpr
	textSectionData.push_back(0xC0 | (xmm_bits << 3) | gpr_bits);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitCvtss2sd(X64Register xmm_dest, X64Register xmm_src) {
	textSectionData.push_back(0xF3);
	textSectionData.push_back(0x0F);
	textSectionData.push_back(0x5A);
	uint8_t dest_bits = static_cast<uint8_t>(xmm_dest) & 0x07;
	uint8_t src_bits = static_cast<uint8_t>(xmm_src) & 0x07;
	uint8_t modrm = 0xC0 | (dest_bits << 3) | src_bits;
	textSectionData.push_back(modrm);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitFloatMovFromFrame(X64Register destinationRegister, int32_t offset, bool is_float) {
	if (frameOffsetUsesCanonicalTop(offset)) {
		X64Register scratch = emitScratchCanonicalFrameTop(X64Register::RAX);
		auto opcodes = generateFloatMovFromMemory(destinationRegister, scratch, offset, is_float);
		textSectionData.insert(textSectionData.end(), opcodes.op_codes.begin(), opcodes.op_codes.begin() + opcodes.size_in_bytes);
		return;
	}
	if (!frameOffsetNeedsAbsoluteAlign(offset)) {
		auto opcodes = generateFloatMovFromFrame(destinationRegister, offset, is_float);
		textSectionData.insert(textSectionData.end(), opcodes.op_codes.begin(), opcodes.op_codes.begin() + opcodes.size_in_bytes);
		return;
	}
	X64Register scratch = emitScratchAlignedFrameBase(X64Register::RAX);
	auto opcodes = generateFloatMovFromMemory(destinationRegister, scratch, offset, is_float);
	textSectionData.insert(textSectionData.end(), opcodes.op_codes.begin(), opcodes.op_codes.begin() + opcodes.size_in_bytes);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitFloatMovToFrame(X64Register sourceRegister, int32_t offset, bool is_float) {
	if (frameOffsetUsesCanonicalTop(offset)) {
		X64Register scratch = emitScratchCanonicalFrameTop(X64Register::RAX);
		auto opcodes = generateFloatMovToMemory(sourceRegister, scratch, offset, is_float);
		textSectionData.insert(textSectionData.end(), opcodes.op_codes.begin(), opcodes.op_codes.begin() + opcodes.size_in_bytes);
		return;
	}
	if (!frameOffsetNeedsAbsoluteAlign(offset)) {
		auto opcodes = generateFloatMovToFrame(sourceRegister, offset, is_float);
		textSectionData.insert(textSectionData.end(), opcodes.op_codes.begin(), opcodes.op_codes.begin() + opcodes.size_in_bytes);
		return;
	}
	X64Register scratch = emitScratchAlignedFrameBase(X64Register::RAX);
	auto opcodes = generateFloatMovToMemory(sourceRegister, scratch, offset, is_float);
	textSectionData.insert(textSectionData.end(), opcodes.op_codes.begin(), opcodes.op_codes.begin() + opcodes.size_in_bytes);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitFloatMovFromMemory(X64Register xmm_dest, X64Register base_reg, int32_t offset, bool is_float) {
		// Assert that xmm_dest is an XMM register
	assert(static_cast<uint8_t>(xmm_dest) >= 16 && static_cast<uint8_t>(xmm_dest) < 32 &&
		   "emitFloatMovFromMemory requires XMM destination register (XMM0-XMM15)");
		// Assert that base_reg is NOT an XMM register
	assert(static_cast<uint8_t>(base_reg) < 16 &&
		   "emitFloatMovFromMemory requires non-XMM base register");

		// Generate the float mov instruction from memory
	auto opcodes = generateFloatMovFromMemory(xmm_dest, base_reg, offset, is_float);
	textSectionData.insert(textSectionData.end(), opcodes.op_codes.begin(), opcodes.op_codes.begin() + opcodes.size_in_bytes);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitFloatMovRegToReg(X64Register xmm_dest, X64Register xmm_src, bool is_double) {
	uint8_t src_xmm_num = static_cast<uint8_t>(xmm_src) - static_cast<uint8_t>(X64Register::XMM0);
	uint8_t dst_xmm_num = static_cast<uint8_t>(xmm_dest) - static_cast<uint8_t>(X64Register::XMM0);
	textSectionData.push_back(is_double ? 0xF2 : 0xF3);
		// REX prefix needed when either register is XMM8-XMM15
	if (dst_xmm_num >= 8 || src_xmm_num >= 8) {
		uint8_t rex = 0x40;
		if (dst_xmm_num >= 8)
			rex |= 0x04;	 // REX.R
		if (src_xmm_num >= 8)
			rex |= 0x01;	 // REX.B
		textSectionData.push_back(rex);
	}
	textSectionData.push_back(0x0F);
	textSectionData.push_back(0x10);
	textSectionData.push_back(static_cast<uint8_t>(0xC0 | ((dst_xmm_num & 0x07) << 3) | (src_xmm_num & 0x07)));
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovdquToFrame(X64Register xmm_src, int32_t offset) {
		// Assert that xmm_src is actually an XMM register (16-31 for XMM0-XMM15)
	assert(static_cast<uint8_t>(xmm_src) >= 16 && static_cast<uint8_t>(xmm_src) < 32 &&
		   "emitMovdquToFrame requires XMM register (XMM0-XMM15)");
	uint8_t xmm_idx = xmm_modrm_bits(xmm_src);

		// MOVDQU [RBP + offset], xmm: F3 0F 7F /r
	textSectionData.push_back(0xF3);	 // movdqu prefix
	if (xmm_idx >= 8) {
		textSectionData.push_back(0x44);	 // REX.R for XMM8-15
	}
	textSectionData.push_back(0x0F);
	textSectionData.push_back(0x7F);	 // movdqu [mem], xmm

		// Encode [RBP + offset]
	if (offset >= -128 && offset <= 127) {
		uint8_t modrm = 0x45 | ((xmm_idx & 0x07) << 3);	// Mod=01, Reg=XMM, R/M=101 (RBP)
		textSectionData.push_back(modrm);
		textSectionData.push_back(static_cast<uint8_t>(offset));
	} else {
		uint8_t modrm = 0x85 | ((xmm_idx & 0x07) << 3);	// Mod=10, Reg=XMM, R/M=101 (RBP)
		textSectionData.push_back(modrm);
		textSectionData.push_back((offset >> 0) & 0xFF);
		textSectionData.push_back((offset >> 8) & 0xFF);
		textSectionData.push_back((offset >> 16) & 0xFF);
		textSectionData.push_back((offset >> 24) & 0xFF);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovDwordPtrImmToRegOffset(X64Register base_reg, int32_t offset, uint32_t imm32) {
		// Assert that base_reg is NOT an XMM register
	assert(static_cast<uint8_t>(base_reg) < 16 &&
		   "emitMovDwordPtrImmToRegOffset requires non-XMM base register");
	uint8_t base_enc = static_cast<uint8_t>(base_reg);
	if (base_enc >= 8) {
		textSectionData.push_back(0x41); // REX.B for R8-R15 bases
	}
		// MOV r/m32, imm32: C7 /0
	textSectionData.push_back(0xC7);

		// ModR/M and offset encoding
	uint8_t base_bits = base_enc & 0x07;
	if (offset == 0 && base_reg != X64Register::RBP && base_reg != X64Register::R13) {
			// Mod=00, no displacement
		textSectionData.push_back(0x00 | base_bits);
	} else if (offset >= -128 && offset <= 127) {
			// Mod=01, 8-bit displacement
		textSectionData.push_back(0x40 | base_bits);
		textSectionData.push_back(static_cast<uint8_t>(offset));
	} else {
			// Mod=10, 32-bit displacement
		textSectionData.push_back(0x80 | base_bits);
		textSectionData.push_back((offset >> 0) & 0xFF);
		textSectionData.push_back((offset >> 8) & 0xFF);
		textSectionData.push_back((offset >> 16) & 0xFF);
		textSectionData.push_back((offset >> 24) & 0xFF);
	}

		// Immediate value (32-bit little-endian)
	textSectionData.push_back((imm32 >> 0) & 0xFF);
	textSectionData.push_back((imm32 >> 8) & 0xFF);
	textSectionData.push_back((imm32 >> 16) & 0xFF);
	textSectionData.push_back((imm32 >> 24) & 0xFF);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovQwordPtrImmToRegOffset(X64Register base_reg, int32_t offset, uint32_t imm32) {
		// Assert that base_reg is NOT an XMM register
	assert(static_cast<uint8_t>(base_reg) < 16 &&
		   "emitMovQwordPtrImmToRegOffset requires non-XMM base register");
	uint8_t base_enc = static_cast<uint8_t>(base_reg);
		// REX.W (+ REX.B for R8-R15 bases) for 64-bit operation
	textSectionData.push_back(static_cast<uint8_t>(0x48 | ((base_enc >= 8) ? 0x01 : 0x00)));

		// MOV r/m64, imm32: C7 /0 (imm32 is sign-extended to 64-bit)
	textSectionData.push_back(0xC7);

		// ModR/M and offset encoding
	uint8_t base_bits = base_enc & 0x07;
	if (offset == 0 && base_reg != X64Register::RBP && base_reg != X64Register::R13) {
			// Mod=00, no displacement
		textSectionData.push_back(0x00 | base_bits);
	} else if (offset >= -128 && offset <= 127) {
			// Mod=01, 8-bit displacement
		textSectionData.push_back(0x40 | base_bits);
		textSectionData.push_back(static_cast<uint8_t>(offset));
	} else {
			// Mod=10, 32-bit displacement
		textSectionData.push_back(0x80 | base_bits);
		textSectionData.push_back((offset >> 0) & 0xFF);
		textSectionData.push_back((offset >> 8) & 0xFF);
		textSectionData.push_back((offset >> 16) & 0xFF);
		textSectionData.push_back((offset >> 24) & 0xFF);
	}

		// Immediate value (32-bit little-endian, will be sign-extended)
	textSectionData.push_back((imm32 >> 0) & 0xFF);
	textSectionData.push_back((imm32 >> 8) & 0xFF);
	textSectionData.push_back((imm32 >> 16) & 0xFF);
	textSectionData.push_back((imm32 >> 24) & 0xFF);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovQwordPtrRegToRegOffset(X64Register base_reg, int32_t offset, X64Register src_reg) {
		// Assert that base_reg is NOT an XMM register
	assert(static_cast<uint8_t>(base_reg) < 16 &&
		   "emitMovQwordPtrRegToRegOffset requires non-XMM base register");
		// Assert that src_reg is NOT an XMM register
	assert(static_cast<uint8_t>(src_reg) < 16 &&
		   "emitMovQwordPtrRegToRegOffset requires non-XMM source register");
		// REX.W prefix for 64-bit operation
	uint8_t rex = 0x48;
	if (static_cast<uint8_t>(src_reg) >= 8)
		rex |= 0x04;	 // REX.R if src is R8-R15
	if (static_cast<uint8_t>(base_reg) >= 8)
		rex |= 0x01; // REX.B if base is R8-R15
	textSectionData.push_back(rex);

		// MOV r/m64, r64: 89 /r
	textSectionData.push_back(0x89);

		// ModR/M encoding
	uint8_t src_bits = (static_cast<uint8_t>(src_reg) & 0x07) << 3;
	uint8_t base_bits = static_cast<uint8_t>(base_reg) & 0x07;

	if (offset == 0 && base_reg != X64Register::RBP && base_reg != X64Register::R13) {
			// Mod=00, no displacement
		textSectionData.push_back(0x00 | src_bits | base_bits);
	} else if (offset >= -128 && offset <= 127) {
			// Mod=01, 8-bit displacement
		textSectionData.push_back(0x40 | src_bits | base_bits);
		textSectionData.push_back(static_cast<uint8_t>(offset));
	} else {
			// Mod=10, 32-bit displacement
		textSectionData.push_back(0x80 | src_bits | base_bits);
		textSectionData.push_back((offset >> 0) & 0xFF);
		textSectionData.push_back((offset >> 8) & 0xFF);
		textSectionData.push_back((offset >> 16) & 0xFF);
		textSectionData.push_back((offset >> 24) & 0xFF);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovImm32(X64Register destinationRegister, uint32_t immediate_value) {
		// MOV r32, imm32 (zero-extends to 64-bit in x64 mode)
		// REX.B prefix needed if destination is R8-R15 (for lower 32-bit access)
	uint8_t reg_encoding = static_cast<uint8_t>(destinationRegister);
	if (reg_encoding >= 8) {
		textSectionData.push_back(0x41); // REX.B for R8-R15
	}
		// MOV r32, imm32 opcode (0xB8 + lower 3 bits of register encoding)
	textSectionData.push_back(0xB8 + (reg_encoding & 0x07));
		// Encode the 32-bit immediate value (little-endian)
	for (int j = 0; j < 4; ++j) {
		textSectionData.push_back(static_cast<uint8_t>((immediate_value >> (j * 8)) & 0xFF));
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovImm64(X64Register destinationRegister, uint64_t immediate_value) {
		// REX prefix: REX.W for 64-bit operation, REX.B if destination is R8-R15
	uint8_t rex_prefix = 0x48; // REX.W
	uint8_t reg_encoding = static_cast<uint8_t>(destinationRegister);
	if (reg_encoding >= 8) {
		rex_prefix |= 0x01; // REX.B for R8-R15
	}
	textSectionData.push_back(rex_prefix);
		// MOV r64, imm64 opcode (0xB8 + lower 3 bits of register encoding)
	textSectionData.push_back(0xB8 + (reg_encoding & 0x07));
		// Encode the 64-bit immediate value (little-endian)
	for (int j = 0; j < 8; ++j) {
		textSectionData.push_back(static_cast<uint8_t>((immediate_value >> (j * 8)) & 0xFF));
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitSubRSP(uint8_t amount) {
	textSectionData.push_back(0x48); // REX.W prefix
	textSectionData.push_back(0x83); // SUB r/m64, imm8
	textSectionData.push_back(0xEC); // ModR/M: RSP
	textSectionData.push_back(amount);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitAddRSP(uint8_t amount) {
	textSectionData.push_back(0x48); // REX.W prefix
	textSectionData.push_back(0x83); // ADD r/m64, imm8
	textSectionData.push_back(0xC4); // ModR/M: RSP
	textSectionData.push_back(amount);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitAndImm64(X64Register reg, uint64_t mask) {
	uint8_t reg_enc = static_cast<uint8_t>(reg);
	uint8_t rex = 0x48 | ((reg_enc >> 3) & 0x01); // REX.W + REX.B branchless
	if (mask <= 0x7F) {
			// AND r/m64, imm8 (sign-extended)
		textSectionData.push_back(rex);
		textSectionData.push_back(0x83);
		textSectionData.push_back(0xE0 | (reg_enc & 0x07));
		textSectionData.push_back(static_cast<uint8_t>(mask));
	} else if (mask <= 0x7FFFFFFF) {
			// AND r/m64, imm32 (sign-extended)
		textSectionData.push_back(rex);
		textSectionData.push_back(0x81);
		textSectionData.push_back(0xE0 | (reg_enc & 0x07));
		uint32_t m = static_cast<uint32_t>(mask);
		textSectionData.push_back(m & 0xFF);
		textSectionData.push_back((m >> 8) & 0xFF);
		textSectionData.push_back((m >> 16) & 0xFF);
		textSectionData.push_back((m >> 24) & 0xFF);
	} else if (mask >= 0xFFFFFFFFFFFFFF80ULL) {
			// AND r/m64, imm8 (sign-extended negative, e.g. 0xFFFFFFFFFFFFFFF8 -> imm8=0xF8)
		textSectionData.push_back(rex);
		textSectionData.push_back(0x83);
		textSectionData.push_back(0xE0 | (reg_enc & 0x07));
		textSectionData.push_back(static_cast<uint8_t>(mask & 0xFF));
	} else if (mask >= 0xFFFFFFFF80000000ULL) {
			// AND r/m64, imm32 (sign-extended negative, e.g. 0xFFFFFFFF80000000 -> imm32=0x80000000)
		textSectionData.push_back(rex);
		textSectionData.push_back(0x81);
		textSectionData.push_back(0xE0 | (reg_enc & 0x07));
		uint32_t m = static_cast<uint32_t>(mask & 0xFFFFFFFF);
		textSectionData.push_back(m & 0xFF);
		textSectionData.push_back((m >> 8) & 0xFF);
		textSectionData.push_back((m >> 16) & 0xFF);
		textSectionData.push_back((m >> 24) & 0xFF);
	} else {
			// Full 64-bit: MOV scratch, imm64; AND reg, scratch
		X64Register scratch = (reg == X64Register::RAX) ? X64Register::RCX : X64Register::RAX;
		uint8_t scratch_enc = static_cast<uint8_t>(scratch);
			// Save scratch if it might be in use - use a simple push/pop
		textSectionData.push_back(0x50 + (scratch_enc & 0x07)); // PUSH scratch
		emitMovImm64(scratch, mask);
		uint8_t rex2 = 0x48 | (((scratch_enc >> 3) & 0x01) << 2) | ((reg_enc >> 3) & 0x01); // REX.W + REX.R(scratch) + REX.B(reg) branchless
		textSectionData.push_back(rex2);
		textSectionData.push_back(0x21); // AND r/m64, r64
		textSectionData.push_back(0xC0 | ((scratch_enc & 0x07) << 3) | (reg_enc & 0x07));
		textSectionData.push_back(0x58 + (scratch_enc & 0x07)); // POP scratch
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitShlImm(X64Register reg, uint8_t shift_amount) {
	uint8_t reg_enc = static_cast<uint8_t>(reg);
	textSectionData.push_back(0x48 | ((reg_enc >> 3) & 0x01)); // REX.W + REX.B branchless
	textSectionData.push_back(0xC1); // SHL r/m64, imm8
	textSectionData.push_back(0xE0 | (reg_enc & 0x07));
	textSectionData.push_back(shift_amount);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitOrReg(X64Register dest, X64Register src) {
	uint8_t dest_enc = static_cast<uint8_t>(dest);
	uint8_t src_enc = static_cast<uint8_t>(src);
	textSectionData.push_back(0x48 | (((src_enc >> 3) & 0x01) << 2) | ((dest_enc >> 3) & 0x01)); // REX.W + REX.R + REX.B branchless
	textSectionData.push_back(0x09); // OR r/m64, r64
	textSectionData.push_back(0xC0 | ((src_enc & 0x07) << 3) | (dest_enc & 0x07));
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitShrImm(X64Register reg, uint8_t shift_amount) {
	uint8_t reg_enc = static_cast<uint8_t>(reg);
	textSectionData.push_back(0x48 | ((reg_enc >> 3) & 0x01)); // REX.W + REX.B branchless
	textSectionData.push_back(0xC1); // SHR r/m64, imm8
	textSectionData.push_back(0xE8 | (reg_enc & 0x07));
	textSectionData.push_back(shift_amount);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitSarImm(X64Register reg, uint8_t shift_amount) {
	uint8_t reg_enc = static_cast<uint8_t>(reg);
	textSectionData.push_back(0x48 | ((reg_enc >> 3) & 0x01)); // REX.W + REX.B branchless
	textSectionData.push_back(0xC1); // SAR r/m64, imm8
	textSectionData.push_back(0xF8 | (reg_enc & 0x07));
	textSectionData.push_back(shift_amount);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitBitfieldExtract(X64Register reg, size_t bit_offset, size_t width, TypeCategory type) {
	if (width == 0 || width > 64) {
		return;
	}
	if (bit_offset > 0) {
		emitShrImm(reg, static_cast<uint8_t>(bit_offset));
	}
	emitAndImm64(reg, bitfieldMask(width));
	// A signed narrow bit-field is sign-extended to its declared type before
	// integral promotion. Place the field sign bit at bit 63 and use SAR.
	if (isSignedType(type) && width < 64) {
		const uint8_t sign_shift = static_cast<uint8_t>(64 - width);
		emitShlImm(reg, sign_shift);
		emitSarImm(reg, sign_shift);
	}
}

template <class TWriterClass>
uint64_t IrToObjConverter<TWriterClass>::bitfieldMask(size_t width) {
	return (width < 64) ? ((1ULL << width) - 1) : ~0ULL;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitCall(std::string_view symbol_name) {
	textSectionData.push_back(0xE8); // CALL rel32
	size_t relocation_offset = textSectionData.size();
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	writer.add_relocation(relocation_offset, symbol_name);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovRegReg(X64Register dest, X64Register src) {
		// MOV r/m64, r64 (opcode 0x89)
		// ModR/M: reg = source, r/m = destination
		// Determine REX prefix based on registers
	uint8_t rex = 0x48; // REX.W for 64-bit
	if (static_cast<uint8_t>(src) >= 8)
		rex |= 0x04;	 // REX.R extends reg field (source)
	if (static_cast<uint8_t>(dest) >= 8)
		rex |= 0x01; // REX.B extends r/m field (dest)

	textSectionData.push_back(rex);
	textSectionData.push_back(0x89); // MOV r/m64, r64

		// ModR/M byte: mod=11 (register), reg=src, r/m=dest
	uint8_t modrm = 0xC0;
	modrm |= ((static_cast<uint8_t>(src) & 0x07) << 3);
	modrm |= (static_cast<uint8_t>(dest) & 0x07);
	textSectionData.push_back(modrm);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovFromMemory(X64Register dest, X64Register base, int32_t offset, size_t size_bytes) {
	OpCodeWithSize opcode_result;
	if (size_bytes == 8) {
		opcode_result = generateMovFromMemory(dest, base, offset);
	} else if (size_bytes == 4) {
		opcode_result = generateMovFromMemory32(dest, base, offset);
	} else if (size_bytes == 2) {
		opcode_result = generateMovFromMemory16(dest, base, offset);
	} else if (size_bytes == 1) {
		opcode_result = generateMovFromMemory8(dest, base, offset);
	} else {
			// Default to 8 bytes
		opcode_result = generateMovFromMemory(dest, base, offset);
	}

		// Emit the opcodes
	for (size_t i = 0; i < opcode_result.size_in_bytes; ++i) {
		textSectionData.push_back(opcode_result.op_codes[i]);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovRegFromMemRegDisp8(X64Register dest, X64Register src_addr, int8_t disp) {
	uint8_t rex = 0x48; // REX.W
	if (static_cast<uint8_t>(dest) >= 8)
		rex |= 0x04;
	if (static_cast<uint8_t>(src_addr) >= 8)
		rex |= 0x01;

	textSectionData.push_back(rex);
	textSectionData.push_back(0x8B); // MOV r64, r/m64

		// ModR/M: mod=01 (indirect + disp8), reg=dest, r/m=src_addr
	uint8_t modrm = 0x40;
	modrm |= ((static_cast<uint8_t>(dest) & 0x07) << 3);
	modrm |= (static_cast<uint8_t>(src_addr) & 0x07);
	textSectionData.push_back(modrm);
	textSectionData.push_back(static_cast<uint8_t>(disp));
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovRegFromMemRegSized(X64Register dest, X64Register src_addr, int size_in_bits) {
	uint8_t src_encoding = static_cast<uint8_t>(src_addr) & 0x07;
	bool needs_disp = (src_encoding == 0x05);  // RBP or R13
	bool needs_sib = (src_encoding == 0x04);	 // RSP or R12
	uint8_t mod_field = needs_disp ? 0x01 : 0x00;

	if (size_in_bits == 8) {
			// MOVZX dest, byte ptr [src_addr]
			// For 8-bit loads, always zero-extend into 32-bit register (dest will be RAX for simplicity in handleDereference)
		assert(dest == X64Register::RAX && "8-bit dereference should use RAX as destination");

			// REX prefix if src_addr is R8-R15
		if (static_cast<uint8_t>(src_addr) >= 8) {
			textSectionData.push_back(0x41); // REX with B bit
		}

			// MOVZX opcode: 0F B6
		textSectionData.push_back(0x0F);
		textSectionData.push_back(0xB6);

			// ModR/M: mod depends on disp, reg=0 (RAX/AL), r/m=src_addr
		uint8_t modrm = (mod_field << 6) | (0x00 << 3) | src_encoding;
		textSectionData.push_back(modrm);

		if (needs_sib) {
			textSectionData.push_back(0x24); // SIB for RSP/R12
		}
		if (needs_disp) {
			textSectionData.push_back(0x00); // disp8 = 0 for RBP/R13
		}
	} else if (size_in_bits == 16) {
			// MOV dest, word ptr [src_addr] - needs 0x66 prefix
		textSectionData.push_back(0x66); // Operand size override

			// REX prefix for extended registers
		uint8_t rex = 0x40;
		if (static_cast<uint8_t>(dest) >= 8)
			rex |= 0x04;	 // R bit
		if (static_cast<uint8_t>(src_addr) >= 8)
			rex |= 0x01;	 // B bit
		if (rex != 0x40) {
			textSectionData.push_back(rex);
		}

		textSectionData.push_back(0x8B); // MOV opcode

		uint8_t modrm = (mod_field << 6);
		modrm |= ((static_cast<uint8_t>(dest) & 0x07) << 3);
		modrm |= src_encoding;
		textSectionData.push_back(modrm);

		if (needs_sib) {
			textSectionData.push_back(0x24);
		}
		if (needs_disp) {
			textSectionData.push_back(0x00);
		}
	} else if (size_in_bits == 32) {
			// MOV dest, dword ptr [src_addr]
		uint8_t rex = 0x40;
		if (static_cast<uint8_t>(dest) >= 8)
			rex |= 0x04;	 // R bit
		if (static_cast<uint8_t>(src_addr) >= 8)
			rex |= 0x01;	 // B bit

			// Only emit REX if we need it for extended registers
		if (rex != 0x40) {
			textSectionData.push_back(rex);
		}

		textSectionData.push_back(0x8B); // MOV opcode

		uint8_t modrm = (mod_field << 6);
		modrm |= ((static_cast<uint8_t>(dest) & 0x07) << 3);
		modrm |= src_encoding;
		textSectionData.push_back(modrm);

		if (needs_sib) {
			textSectionData.push_back(0x24);
		}
		if (needs_disp) {
			textSectionData.push_back(0x00);
		}
	} else {
			// 64-bit (default): MOV dest, qword ptr [src_addr]
		uint8_t rex = 0x48; // REX.W for 64-bit
		if (static_cast<uint8_t>(dest) >= 8)
			rex |= 0x04;	 // R bit
		if (static_cast<uint8_t>(src_addr) >= 8)
			rex |= 0x01;	 // B bit

		textSectionData.push_back(rex);
		textSectionData.push_back(0x8B); // MOV opcode

		uint8_t modrm = (mod_field << 6);
		modrm |= ((static_cast<uint8_t>(dest) & 0x07) << 3);
		modrm |= src_encoding;
		textSectionData.push_back(modrm);

		if (needs_sib) {
			textSectionData.push_back(0x24);
		}
		if (needs_disp) {
			textSectionData.push_back(0x00);
		}
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitTestRegReg(X64Register reg) {
	uint8_t rex = 0x48; // REX.W
	if (static_cast<uint8_t>(reg) >= static_cast<uint8_t>(X64Register::R8)) {
			// TEST r/m64, r64 uses both ModR/M reg and r/m fields. For TEST reg,reg
			// with an extended register (R8-R15), set both REX.R and REX.B.
		rex |= 0x04; // REX.R
		rex |= 0x01; // REX.B
	}
	textSectionData.push_back(rex);
	textSectionData.push_back(0x85); // TEST r64, r64

		// ModR/M: mod=11, reg=reg, r/m=reg
	uint8_t modrm = 0xC0;
	uint8_t reg_val = static_cast<uint8_t>(reg) & 0x07;
	modrm |= (reg_val << 3) | reg_val;
	textSectionData.push_back(modrm);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitTestAL() {
	textSectionData.push_back(0x84); // TEST r/m8, r8
	textSectionData.push_back(0xC0); // ModR/M: AL, AL
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitLeaRipRelativeWithRelocation(X64Register dest, std::string_view symbol_name) {
	uint8_t rex = 0x48; // REX.W
	if (static_cast<uint8_t>(dest) >= 8)
		rex |= 0x04;

	textSectionData.push_back(rex);
	textSectionData.push_back(0x8D); // LEA r64, m

		// ModR/M: mod=00, reg=dest, r/m=101 (RIP-relative)
	uint8_t modrm = 0x05;
	modrm |= ((static_cast<uint8_t>(dest) & 0x07) << 3);
	textSectionData.push_back(modrm);

		// LEA uses RIP-relative addressing for data symbols
		// Use R_X86_64_PC32 (not PLT32) for data references like typeinfo
	size_t relocation_offset = textSectionData.size();
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);

	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			// For ELF: Use R_X86_64_PC32 for data symbols (typeinfo, vtables, etc.)
			// PLT32 is only for function calls
		writer.add_relocation(relocation_offset, std::string(symbol_name), 2 /* R_X86_64_PC32 */);
	} else {
			// For COFF: Use default relocation type
		writer.add_relocation(relocation_offset, std::string(symbol_name));
	}
}

template <class TWriterClass>
uint32_t IrToObjConverter<TWriterClass>::emitMovRipRelative(X64Register dest, int size_in_bits) {
		// For 64-bit: MOV RAX, [RIP + disp32] - 48 8B 05 [disp32]
		// For 32-bit: MOV EAX, [RIP + disp32] - 8B 05 [disp32]
		// For 16-bit: MOVZX EAX, word [RIP + disp32] - 0F B7 05 [disp32]
		// For 8-bit:  MOVZX EAX, byte [RIP + disp32] - 0F B6 05 [disp32]
	uint8_t dest_val = static_cast<uint8_t>(dest);
	uint8_t dest_bits = dest_val & 0x07;

		// Handle small sizes with MOVZX to zero-extend
		// For extended registers (R8-R15), REX.R (0x44) must precede the 0F Bx opcode
	uint8_t needs_rex_r = (dest_val >> 3) & 0x01; // 1 if R8-R15, else 0
	if (size_in_bits <= 8) {
			// MOVZX r32, byte ptr [RIP + disp32]: [44] 0F B6 05+reg [disp32]
		size_t base = textSectionData.size();
		textSectionData.resize(base + 7 + needs_rex_r);
		uint8_t* p = textSectionData.data() + base;
		if (needs_rex_r)
			*p++ = 0x44; // REX.R for R8-R15
		p[0] = 0x0F;
		p[1] = 0xB6; // MOVZX r32, r/m8
		p[2] = 0x05 | (dest_bits << 3); // ModR/M: reg, [RIP + disp32]
		p[3] = 0x00; // disp32 placeholder
		p[4] = 0x00;
		p[5] = 0x00;
		p[6] = 0x00;
		return static_cast<uint32_t>(base + 3 + needs_rex_r);
	} else if (size_in_bits == 16) {
			// MOVZX r32, word ptr [RIP + disp32]: [44] 0F B7 05+reg [disp32]
		size_t base = textSectionData.size();
		textSectionData.resize(base + 7 + needs_rex_r);
		uint8_t* p = textSectionData.data() + base;
		if (needs_rex_r)
			*p++ = 0x44; // REX.R for R8-R15
		p[0] = 0x0F;
		p[1] = 0xB7; // MOVZX r32, r/m16
		p[2] = 0x05 | (dest_bits << 3); // ModR/M: reg, [RIP + disp32]
		p[3] = 0x00; // disp32 placeholder
		p[4] = 0x00;
		p[5] = 0x00;
		p[6] = 0x00;
		return static_cast<uint32_t>(base + 3 + needs_rex_r);
	}

		// For 32-bit and 64-bit, use regular MOV
		// For RIP-relative MOV, destination is in the REG field of ModR/M (R/M=101 is fixed),
		// so REX.R (bit 2 = 0x04) extends it — not REX.B (bit 0 = 0x01)
	uint8_t needs_rex_w = (size_in_bits == 64) ? 0x08 : 0x00;
	uint8_t rex_r_bit = needs_rex_r << 2; // shift flag to REX.R position (bit 2 = 0x04)
	uint8_t rex = 0x40 | needs_rex_w | rex_r_bit;
		// Only emit REX if any bits are set beyond base 0x40
	uint8_t emit_rex = (needs_rex_w | rex_r_bit) != 0;
		// Use reserve + direct writes for branchless emission
	size_t base = textSectionData.size();
	textSectionData.resize(base + 6 + emit_rex);
	uint8_t* p = textSectionData.data() + base;
		// Branchless write: if emit_rex, write rex and shift; else start at opcode
	p[0] = emit_rex ? rex : 0x8B;
	p[emit_rex] = 0x8B; // MOV r32/r64, r/m32/r/m64
	p[1 + emit_rex] = 0x05 | (dest_bits << 3); // ModR/M: reg, [RIP + disp32]
		// disp32 placeholder (4 bytes of zeros)
	p[2 + emit_rex] = 0x00;
	p[3 + emit_rex] = 0x00;
	p[4 + emit_rex] = 0x00;
	p[5 + emit_rex] = 0x00;
	return static_cast<uint32_t>(base + 2 + emit_rex);
}

template <class TWriterClass>
uint32_t IrToObjConverter<TWriterClass>::emitFloatMovRipRelative(X64Register xmm_dest, bool is_float) {
		// MOVSD XMM0, [RIP + disp32]: F2 0F 10 05 [disp32]
		// MOVSS XMM0, [RIP + disp32]: F3 0F 10 05 [disp32]
		// For XMM8-XMM15: F2 44 0F 10 05 [disp32] (REX.R prefix needed)
	textSectionData.push_back(is_float ? 0xF3 : 0xF2);

		// REX prefix if XMM8-XMM15
	if (xmm_needs_rex(xmm_dest)) {
		textSectionData.push_back(0x44); // REX.R for XMM8-XMM15
	}

	textSectionData.push_back(0x0F);
	textSectionData.push_back(0x10); // MOVSD/MOVSS xmm, m (load variant)
	uint8_t xmm_bits = static_cast<uint8_t>(xmm_dest) & 0x07;
	textSectionData.push_back(0x05 | (xmm_bits << 3)); // ModR/M: XMMn, [RIP + disp32]

	uint32_t reloc_offset = static_cast<uint32_t>(textSectionData.size());
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	return reloc_offset;
}

template <class TWriterClass>
uint32_t IrToObjConverter<TWriterClass>::emitMovRipRelativeStore(X64Register src, int size_in_bits) {
		// For 64-bit: MOV [RIP + disp32], RAX - 48 89 05 [disp32]
		// For 32-bit: MOV [RIP + disp32], EAX - 89 05 [disp32]
		// For 16-bit: MOV WORD PTR [RIP + disp32], AX - 66 [44] 89 05 [disp32]
		// For 8-bit:  MOV BYTE PTR [RIP + disp32], AL - [40|44] 88 05 [disp32]
	uint8_t src_val = static_cast<uint8_t>(src);
	uint8_t src_bits = src_val & 0x07;

	if (size_in_bits <= 8) {
			// MOV BYTE PTR [RIP + disp32], reg8: [REX] 88 ModRM d0 d1 d2 d3
			// REX needed for reg >= 4: 0x40 base, plus REX.R (0x04) if extended (reg >= 8)
		bool needs_rex = src_val >= 4;
		uint8_t rex_byte = static_cast<uint8_t>(0x40 | ((src_val >> 3) << 2));
		size_t base = textSectionData.size();
		textSectionData.resize(base + 6 + needs_rex);
		uint8_t* p = textSectionData.data() + base;
		if (needs_rex)
			*p++ = rex_byte;
		p[0] = 0x88; // MOV r/m8, r8
		p[1] = 0x05 | (src_bits << 3); // ModR/M: reg, [RIP + disp32]
		p[2] = 0x00; // disp32 placeholder
		p[3] = 0x00;
		p[4] = 0x00;
		p[5] = 0x00;
		return static_cast<uint32_t>(base + 2 + needs_rex);
	} else if (size_in_bits == 16) {
			// MOV WORD PTR [RIP + disp32], reg16: 66 [REX] 89 ModRM d0 d1 d2 d3
		uint8_t needs_rex_r = (src_val >> 3) & 0x01; // 1 if R8-R15
		size_t base = textSectionData.size();
		textSectionData.resize(base + 7 + needs_rex_r);
		uint8_t* p = textSectionData.data() + base;
		*p++ = 0x66; // operand-size prefix
		if (needs_rex_r)
			*p++ = 0x44; // REX.R for R8-R15
		p[0] = 0x89; // MOV r/m16, r16
		p[1] = 0x05 | (src_bits << 3); // ModR/M: reg, [RIP + disp32]
		p[2] = 0x00; // disp32 placeholder
		p[3] = 0x00;
		p[4] = 0x00;
		p[5] = 0x00;
		return static_cast<uint32_t>(base + 3 + needs_rex_r);
	}

		// For 32-bit and 64-bit, use regular MOV
		// For RIP-relative MOV, source is in the REG field of ModR/M (R/M=101 is fixed),
		// so REX.R (bit 2 = 0x04) extends it — not REX.B (bit 0 = 0x01)
	uint8_t needs_rex_w = (size_in_bits == 64) ? 0x08 : 0x00;
	uint8_t needs_rex_r = ((src_val >> 3) & 0x01) << 2; // 0x04 if R8-R15, else 0
	uint8_t rex = 0x40 | needs_rex_w | needs_rex_r;
		// Only emit REX if any bits are set beyond base 0x40
	uint8_t emit_rex = (needs_rex_w | needs_rex_r) != 0;
		// Use reserve + direct writes for branchless emission
	size_t base = textSectionData.size();
	textSectionData.resize(base + 6 + emit_rex);
	uint8_t* p = textSectionData.data() + base;
		// Branchless write: if emit_rex, write rex and shift; else start at opcode
	p[0] = emit_rex ? rex : 0x89;
	p[emit_rex] = 0x89; // MOV r/m32/r/m64, r32/r64 (store variant)
	p[1 + emit_rex] = 0x05 | (src_bits << 3); // ModR/M: reg, [RIP + disp32]
		// disp32 placeholder (4 bytes of zeros)
	p[2 + emit_rex] = 0x00;
	p[3 + emit_rex] = 0x00;
	p[4 + emit_rex] = 0x00;
	p[5 + emit_rex] = 0x00;
	return static_cast<uint32_t>(base + 2 + emit_rex);
}

template <class TWriterClass>
uint32_t IrToObjConverter<TWriterClass>::emitFloatMovRipRelativeStore(X64Register xmm_src, bool is_float) {
		// MOVSD [RIP + disp32], XMM0: F2 0F 11 05 [disp32]
		// MOVSS [RIP + disp32], XMM0: F3 0F 11 05 [disp32]
	textSectionData.push_back(is_float ? 0xF3 : 0xF2);
	textSectionData.push_back(0x0F);
	textSectionData.push_back(0x11); // MOVSD/MOVSS m, xmm (store variant)
	uint8_t xmm_bits = static_cast<uint8_t>(xmm_src) & 0x07;
	textSectionData.push_back(0x05 | (xmm_bits << 3)); // ModR/M: XMMn, [RIP + disp32]

	uint32_t reloc_offset = static_cast<uint32_t>(textSectionData.size());
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	return reloc_offset;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitCmpRegReg(X64Register r1, X64Register r2) {
	uint8_t rex = 0x48; // REX.W for 64-bit
	if (static_cast<uint8_t>(r1) >= 8)
		rex |= 0x01; // REX.B
	if (static_cast<uint8_t>(r2) >= 8)
		rex |= 0x04; // REX.R

	textSectionData.push_back(rex);
	textSectionData.push_back(0x39); // CMP r/m64, r64

		// ModR/M: mod=11 (register), reg=r2, r/m=r1
	uint8_t modrm = 0xC0;
	modrm |= ((static_cast<uint8_t>(r2) & 0x07) << 3);
	modrm |= (static_cast<uint8_t>(r1) & 0x07);
	textSectionData.push_back(modrm);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitCmpRegWithMem(X64Register reg, X64Register mem_base) {
		// CMP reg, [mem_base]
	uint8_t rex = 0x48; // REX.W
	if (static_cast<uint8_t>(reg) >= 8)
		rex |= 0x04; // REX.R
	if (static_cast<uint8_t>(mem_base) >= 8)
		rex |= 0x01; // REX.B

	textSectionData.push_back(rex);
	textSectionData.push_back(0x3B); // CMP r64, r/m64

		// ModR/M: mod=00 (no disp), reg=reg, r/m=mem_base
	uint8_t modrm = 0x00;
	modrm |= ((static_cast<uint8_t>(reg) & 0x07) << 3);
	modrm |= (static_cast<uint8_t>(mem_base) & 0x07);
	textSectionData.push_back(modrm);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitJumpIfZero(int8_t offset) {
	textSectionData.push_back(0x74); // JZ rel8
	textSectionData.push_back(static_cast<uint8_t>(offset));
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitJumpIfEqual(int8_t offset) {
	textSectionData.push_back(0x74); // JE rel8 (same as JZ)
	textSectionData.push_back(static_cast<uint8_t>(offset));
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitJumpIfNotZero(int8_t offset) {
	textSectionData.push_back(0x75); // JNZ rel8
	textSectionData.push_back(static_cast<uint8_t>(offset));
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitJumpUnconditional(int8_t offset) {
	textSectionData.push_back(0xEB); // JMP rel8
	textSectionData.push_back(static_cast<uint8_t>(offset));
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitXorRegReg(X64Register reg) {
		// XOR reg, reg (zero register)
	uint8_t rex = 0x48; // REX.W
	if (static_cast<uint8_t>(reg) >= 8)
		rex |= 0x05; // REX.R | REX.B

	textSectionData.push_back(rex);
	textSectionData.push_back(0x31); // XOR r/m64, r64

		// ModR/M: mod=11, reg=reg, r/m=reg
	uint8_t modrm = 0xC0;
	modrm |= ((static_cast<uint8_t>(reg) & 0x07) << 3);
	modrm |= (static_cast<uint8_t>(reg) & 0x07);
	textSectionData.push_back(modrm);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitRepMovsb() {
	textSectionData.push_back(0xF3); // REP prefix
	textSectionData.push_back(0xA4); // MOVSB
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovToRSPDisp8(X64Register sourceRegister, int8_t displacement) {
		// MOV [RSP+disp8], reg
	uint8_t rex = 0x48; // REX.W for 64-bit
	if (static_cast<uint8_t>(sourceRegister) >= 8) {
		rex |= 0x04; // REX.R for extended register
	}
	textSectionData.push_back(rex);
	textSectionData.push_back(0x89); // MOV r/m64, r64
		// ModR/M: mod=01 (disp8), reg=sourceRegister, r/m=100 (SIB follows)
	uint8_t modrm = 0x44 | ((static_cast<uint8_t>(sourceRegister) & 0x07) << 3);
	textSectionData.push_back(modrm);
	textSectionData.push_back(0x24); // SIB: scale=0, index=RSP(4), base=RSP(4)
	textSectionData.push_back(static_cast<uint8_t>(displacement));
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovImmToRSPDisp8(int8_t displacement, uint32_t immediate_value) {
		// MOV DWORD PTR [RSP+disp8], imm32
	textSectionData.push_back(0xC7);
	textSectionData.push_back(0x44);
	textSectionData.push_back(0x24);
	textSectionData.push_back(static_cast<uint8_t>(displacement));
	textSectionData.push_back(static_cast<uint8_t>(immediate_value & 0xFF));
	textSectionData.push_back(static_cast<uint8_t>((immediate_value >> 8) & 0xFF));
	textSectionData.push_back(static_cast<uint8_t>((immediate_value >> 16) & 0xFF));
	textSectionData.push_back(static_cast<uint8_t>((immediate_value >> 24) & 0xFF));
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitLeaFromRSPDisp8(X64Register destinationRegister, int8_t displacement) {
		// LEA reg, [RSP+disp8]
	uint8_t rex = 0x48; // REX.W for 64-bit
	if (static_cast<uint8_t>(destinationRegister) >= 8) {
		rex |= 0x04; // REX.R for extended register
	}
	textSectionData.push_back(rex);
	textSectionData.push_back(0x8D); // LEA
		// ModR/M: mod=01 (disp8), reg=destinationRegister, r/m=100 (SIB follows)
	uint8_t modrm = 0x44 | ((static_cast<uint8_t>(destinationRegister) & 0x07) << 3);
	textSectionData.push_back(modrm);
	textSectionData.push_back(0x24); // SIB: scale=0, index=RSP(4), base=RSP(4)
	textSectionData.push_back(static_cast<uint8_t>(displacement));
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitRet() {
	textSectionData.push_back(0xC3); // RET
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitMovRegImm8(X64Register reg, uint8_t imm) {
		// MOV reg, imm8 (using AL/BL/CL etc. encoding)
	if (reg == X64Register::RAX) {
		textSectionData.push_back(0xB0); // MOV AL, imm8
		textSectionData.push_back(imm);
	} else {
			// For other registers, use MOV r8, imm8
		uint8_t rex = 0x40; // REX prefix (needed for SPL, BPL, SIL, DIL)
		if (static_cast<uint8_t>(reg) >= 8)
			rex |= 0x01; // REX.B
		textSectionData.push_back(rex);

		uint8_t opcode = 0xB0 + (static_cast<uint8_t>(reg) & 0x07);
		textSectionData.push_back(opcode);
		textSectionData.push_back(imm);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitPushReg(X64Register reg) {
	uint8_t opcode = 0x50 + (static_cast<uint8_t>(reg) & 0x07);
	if (static_cast<uint8_t>(reg) >= 8) {
		textSectionData.push_back(0x41); // REX.B
	}
	textSectionData.push_back(opcode);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitPopReg(X64Register reg) {
	uint8_t opcode = 0x58 + (static_cast<uint8_t>(reg) & 0x07);
	if (static_cast<uint8_t>(reg) >= 8) {
		textSectionData.push_back(0x41); // REX.B
	}
	textSectionData.push_back(opcode);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitIncReg(X64Register reg) {
	uint8_t rex = 0x48; // REX.W
	if (static_cast<uint8_t>(reg) >= 8)
		rex |= 0x01; // REX.B

	textSectionData.push_back(rex);
	textSectionData.push_back(0xFF); // INC/DEC r/m64

		// ModR/M: mod=11, reg=0 (INC), r/m=reg
	uint8_t modrm = 0xC0;
	modrm |= (static_cast<uint8_t>(reg) & 0x07);
	textSectionData.push_back(modrm);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitCmpRegImm32(X64Register reg, uint32_t imm) {
	uint8_t rex = 0x48; // REX.W
	if (static_cast<uint8_t>(reg) >= 8)
		rex |= 0x01; // REX.B

	textSectionData.push_back(rex);

	if (reg == X64Register::RAX) {
		textSectionData.push_back(0x3D); // CMP EAX, imm32 (shorter encoding)
	} else {
		textSectionData.push_back(0x81); // CMP r/m64, imm32
			// ModR/M: mod=11, reg=7 (CMP), r/m=reg
		uint8_t modrm = 0xF8 | (static_cast<uint8_t>(reg) & 0x07);
		textSectionData.push_back(modrm);
	}

		// Emit imm32 (little-endian)
	textSectionData.push_back(static_cast<uint8_t>(imm));
	textSectionData.push_back(static_cast<uint8_t>(imm >> 8));
	textSectionData.push_back(static_cast<uint8_t>(imm >> 16));
	textSectionData.push_back(static_cast<uint8_t>(imm >> 24));
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitJumpIfAbove(int8_t offset) {
	textSectionData.push_back(0x77); // JA rel8 (unsigned >)
	textSectionData.push_back(static_cast<uint8_t>(offset));
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitJumpIfBelow(int8_t offset) {
	textSectionData.push_back(0x72); // JB rel8 (unsigned <)
	textSectionData.push_back(static_cast<uint8_t>(offset));
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitLeaRegScaledIndex(X64Register dest, X64Register base, X64Register index, uint8_t scale, int8_t disp) {
		// LEA dest, [base + index*scale + disp]
	uint8_t rex = 0x48; // REX.W
	if (static_cast<uint8_t>(dest) >= 8)
		rex |= 0x04; // REX.R
	if (static_cast<uint8_t>(index) >= 8)
		rex |= 0x02; // REX.X
	if (static_cast<uint8_t>(base) >= 8)
		rex |= 0x01; // REX.B

	textSectionData.push_back(rex);
	textSectionData.push_back(0x8D); // LEA r64, m

		// ModR/M: mod=01 (disp8), reg=dest, r/m=100 (SIB follows)
	uint8_t modrm = 0x44;
	modrm |= ((static_cast<uint8_t>(dest) & 0x07) << 3);
	textSectionData.push_back(modrm);

		// SIB: scale, index, base
	uint8_t scale_bits = 0;
	if (scale == 2)
		scale_bits = 1;
	else if (scale == 4)
		scale_bits = 2;
	else if (scale == 8)
		scale_bits = 3;

	uint8_t sib = (scale_bits << 6) | ((static_cast<uint8_t>(index) & 0x07) << 3) | (static_cast<uint8_t>(base) & 0x07);
	textSectionData.push_back(sib);

		// disp8
	textSectionData.push_back(static_cast<uint8_t>(disp));
}

template <class TWriterClass>
X64Register IrToObjConverter<TWriterClass>::allocateRegisterWithSpilling() {
	return allocateRegisterWithSpilling(X64Register::Count);
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::isRestrictedCatchFuncletRegister(X64Register reg) const {
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
		return false;
	}
	if (!in_catch_funclet_) {
		return false;
	}
	switch (reg) {
	case X64Register::RBX:
	case X64Register::RSI:
	case X64Register::RDI:
	case X64Register::R12:
	case X64Register::R13:
	case X64Register::R14:
	case X64Register::R15:
		return true;
	default:
		return false;
	}
}

template <class TWriterClass>
X64Register IrToObjConverter<TWriterClass>::allocateRegisterWithSpilling(X64Register exclude) {
		// Try to allocate a free register first (excluding the specified one)
	for (auto& reg : regAlloc.registers) {
		if (!reg.isAllocated && reg.reg < X64Register::XMM0 && reg.reg != exclude && !isRestrictedCatchFuncletRegister(reg.reg)) {
			reg.isAllocated = true;
			return reg.reg;
		}
	}

		// No free registers - need to spill one (excluding the specified one)
	auto reg_to_spill = [&]() -> std::optional<X64Register> {
		X64Register best_candidate = X64Register::Count;
		bool found_dirty = false;
		for (size_t i = static_cast<size_t>(X64Register::RAX); i <= static_cast<size_t>(X64Register::R15); ++i) {
			const auto& reg = regAlloc.registers[i];
			if (!reg.isAllocated || reg.reg == X64Register::RSP || reg.reg == X64Register::RBP || reg.reg == exclude || isRestrictedCatchFuncletRegister(reg.reg)) {
				continue;
			}
			if (!reg.isDirty) {
				return reg.reg;
			}
			if (best_candidate == X64Register::Count) {
				best_candidate = reg.reg;
				found_dirty = true;
			}
		}
		if (found_dirty) {
			return best_candidate;
		}
		return std::nullopt;
	}();
	if (!reg_to_spill.has_value()) {
		throw InternalError("No registers available for spilling");
	}

	X64Register spill_reg = reg_to_spill.value();
	auto& reg_info = regAlloc.registers[static_cast<int>(spill_reg)];

		// If the register is dirty, write it back to the stack using size-appropriate MOV
	if (reg_info.isDirty && reg_info.stackVariableOffset != INT_MIN) {
		emitMovToFrameSized(
			SizedRegister{spill_reg, 64, false},	 // source: 64-bit register
			SizedStackSlot{reg_info.stackVariableOffset, reg_info.size_in_bits.value, false}	 // dest: sized stack slot
		);
	}

		// Release the register and allocate it again
	regAlloc.release(spill_reg);
	reg_info.isAllocated = true;
	return spill_reg;
}

template <class TWriterClass>
X64Register IrToObjConverter<TWriterClass>::allocateRegisterWithSpilling(X64Register exclude1, X64Register exclude2) {
		// Try to allocate a free register first (excluding both specified registers)
	for (auto& reg : regAlloc.registers) {
		if (!reg.isAllocated && reg.reg < X64Register::XMM0 && reg.reg != exclude1 && reg.reg != exclude2 && !isRestrictedCatchFuncletRegister(reg.reg)) {
			reg.isAllocated = true;
			return reg.reg;
		}
	}

		// No free registers - need to spill one (excluding both specified registers)
	auto reg_to_spill = [&]() -> std::optional<X64Register> {
		X64Register best_candidate = X64Register::Count;
		bool found_dirty = false;
		for (size_t i = static_cast<size_t>(X64Register::RAX); i <= static_cast<size_t>(X64Register::R15); ++i) {
			const auto& reg = regAlloc.registers[i];
			if (!reg.isAllocated || reg.reg == X64Register::RSP || reg.reg == X64Register::RBP || reg.reg == exclude1 || reg.reg == exclude2 || isRestrictedCatchFuncletRegister(reg.reg)) {
				continue;
			}
			if (!reg.isDirty) {
				return reg.reg;
			}
			if (best_candidate == X64Register::Count) {
				best_candidate = reg.reg;
				found_dirty = true;
			}
		}
		if (found_dirty) {
			return best_candidate;
		}
		return std::nullopt;
	}();
	if (!reg_to_spill.has_value()) {
		throw InternalError("No registers available for spilling");
	}

	X64Register spill_reg = reg_to_spill.value();
	auto& reg_info = regAlloc.registers[static_cast<int>(spill_reg)];

		// If the register is dirty, write it back to the stack using size-appropriate MOV
	if (reg_info.isDirty && reg_info.stackVariableOffset != INT_MIN) {
		emitMovToFrameSized(
			SizedRegister{spill_reg, 64, false},	 // source: 64-bit register
			SizedStackSlot{reg_info.stackVariableOffset, reg_info.size_in_bits.value, false}	 // dest: sized stack slot
		);
	}

		// Release the register and allocate it again
	regAlloc.release(spill_reg);
	reg_info.isAllocated = true;
	return spill_reg;
}

template <class TWriterClass>
X64Register IrToObjConverter<TWriterClass>::allocateXMMRegisterWithSpilling() {
	return allocateXMMRegisterWithSpilling(X64Register::Count);
}

template <class TWriterClass>
X64Register IrToObjConverter<TWriterClass>::allocateXMMRegisterWithSpilling(X64Register exclude) {
		// Try to allocate a free XMM register first
	for (size_t i = static_cast<size_t>(X64Register::XMM0); i <= static_cast<size_t>(X64Register::XMM15); ++i) {
		if (!regAlloc.registers[i].isAllocated && regAlloc.registers[i].reg != exclude) {
			regAlloc.registers[i].isAllocated = true;
			return regAlloc.registers[i].reg;
		}
	}

		// No free XMM registers - need to spill one
	auto reg_to_spill = [&]() -> std::optional<X64Register> {
		X64Register best_candidate = X64Register::Count;
		bool found_dirty = false;
		for (size_t i = static_cast<size_t>(X64Register::XMM0); i <= static_cast<size_t>(X64Register::XMM15); ++i) {
			const auto& reg = regAlloc.registers[i];
			if (!reg.isAllocated || reg.reg == exclude) {
				continue;
			}
			if (!reg.isDirty) {
				return reg.reg;
			}
			if (best_candidate == X64Register::Count) {
				best_candidate = reg.reg;
				found_dirty = true;
			}
		}
		if (found_dirty) {
			return best_candidate;
		}
		return std::nullopt;
	}();
	if (!reg_to_spill.has_value()) {
		throw InternalError("No XMM registers available for spilling");
	}

	X64Register spill_reg = reg_to_spill.value();
	auto& reg_info = regAlloc.registers[static_cast<int>(spill_reg)];

		// If the register is dirty, write it back to the stack
	if (reg_info.isDirty && reg_info.stackVariableOffset != INT_MIN) {
		int spill_size_bits = reg_info.size_in_bits.value;
		if (spill_size_bits <= 0) {
			for (auto scope_it = variable_scopes.rbegin(); scope_it != variable_scopes.rend() && spill_size_bits <= 0; ++scope_it) {
				for (const auto& [_, variable_info] : scope_it->variables) {
					if (variable_info.offset == reg_info.stackVariableOffset && variable_info.size_in_bits.is_set()) {
						spill_size_bits = variable_info.size_in_bits.value;
						break;
					}
				}
			}
		}
		if (spill_size_bits <= 0) {
			auto ref_info = getIndirectStackInfo(reg_info.stackVariableOffset);
			if (ref_info.has_value() && ref_info->value_size_bits.is_set()) {
				spill_size_bits = ref_info->value_size_bits.value;
			}
		}
		if (spill_size_bits <= 0) {
			throw InternalError("Missing XMM spill size metadata for stack offset " + std::to_string(reg_info.stackVariableOffset));
		}

			// For XMM registers, use float mov to frame
		bool is_float = spill_size_bits <= 32;
		emitFloatMovToFrame(spill_reg, reg_info.stackVariableOffset, is_float);
	}

		// Release the register and allocate it again
	regAlloc.release(spill_reg);
	reg_info.isAllocated = true;
	return spill_reg;
}

template <class TWriterClass>
std::optional<SysVAbiValueLayout> IrToObjConverter<TWriterClass>::classifySysVAggregate(const TypedValue& arg) const {
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
		// Classify every by-value aggregate from canonical layout, including single-eightbyte
		// SSE-only values that must use XMM registers rather than the legacy GPR path.
		if (isIrStructType(arg.effectiveIrType()) && arg.size_in_bits.value > 0 &&
			!arg.pointer_depth.is_pointer() && !arg.is_reference()) {
			if (!arg.type_index.is_valid()) {
				throw InternalError(
					"SysV ABI classification requires canonical type identity for by-value aggregates");
			}
			return TargetABI::classifySysVValue(
				arg.type_index, arg.size_in_bits, arg.pointer_depth.value, arg.is_reference());
		}
	}
	return std::nullopt;
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::shouldPassStructByAddress(const TypedValue& arg) const {
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
		// SysV passes MEMORY-class aggregates in the overflow area by value. A pointer
		// is used only for an indirect result, not as a replacement parameter ABI.
		return false;
	}
	const bool is_record = isIrStructType(arg.effectiveIrType()) && arg.pointer_depth.value == 0 && !arg.is_reference();
	return recordParameterIsPassedIndirectly(false, is_record, arg.size_in_bits.value, true);
}

template <class TWriterClass>
int IrToObjConverter<TWriterClass>::getWin64SmallIndirectArgumentCopySize(const TypedValue& arg) const {
	if (!isIrStructType(arg.effectiveIrType()) || arg.pointer_depth.value != 0 || arg.is_reference()) {
		return 0;
	}
	const TypeInfo* type_info = tryGetTypeInfo(arg.type_index);
	const int size_in_bits = arg.storage == ValueStorage::ContainsAddress && type_info != nullptr ? type_info->sizeInBits().value : arg.size_in_bits.value;
	if (size_in_bits <= 0 || size_in_bits > 64 || isWin64DirectAggregateSize(size_in_bits)) {
		return 0;
	}
	// [dcl.init]: an object representation copy is sufficient for a trivial parameter.
	return isStructTrivialForCalls(type_info ? type_info->getStructInfo() : nullptr) ? toBytesExact(SizeInBits{size_in_bits}).value : 0;
}

// A caller-owned record copy starts at a 16-byte aligned address beyond the overflow arguments.
static constexpr size_t win64_argument_copy_alignment = 16;

static size_t getWin64ArgumentCopyStart(size_t argument_area) {
	return (argument_area + win64_argument_copy_alignment - 1) & ~(win64_argument_copy_alignment - 1);
}

template <class TWriterClass>
size_t IrToObjConverter<TWriterClass>::getWin64CallArgumentAreaSize(std::span<const TypedValue> args, size_t implicit_positions) const {
	const size_t argument_area = getWin64OutgoingArgumentAreaSize(args.size() + implicit_positions);
	const auto copy_count = std::ranges::count_if(args, [this](const TypedValue& arg) {
		return getWin64SmallIndirectArgumentCopySize(arg) > 0;
	});
	if (copy_count == 0) {
		return argument_area;
	}
	return getWin64ArgumentCopyStart(argument_area) + static_cast<size_t>(copy_count) * win64_argument_copy_alignment;
}

template <class TWriterClass>
std::vector<int32_t> IrToObjConverter<TWriterClass>::emitWin64SmallIndirectArgumentCopies(std::span<const TypedValue> args, size_t implicit_positions) {
	std::vector<int32_t> offsets;
	if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
		size_t copy_offset = getWin64ArgumentCopyStart(getWin64OutgoingArgumentAreaSize(args.size() + implicit_positions));
		for (size_t i = 0; i < args.size(); ++i) {
			const TypedValue& arg = args[i];
			const int copy_size = getWin64SmallIndirectArgumentCopySize(arg);
			if (copy_size == 0) {
				continue;
			}
			if (offsets.empty()) {
				offsets.resize(args.size());
			}
			const int32_t offset = static_cast<int32_t>(copy_offset);
			offsets[i] = offset;
			copy_offset += win64_argument_copy_alignment;
			const X64Register copy_register = allocateRegisterWithSpilling();
			if (isImmediateAggregateValue(arg)) {
				materializeImmediateAggregateEightbyteInGpr(arg, copy_register);
				emitStoreToRSP(textSectionData, copy_register, offset);
			} else {
				const X64Register source_address = allocateRegisterWithSpilling(copy_register);
				if (!emitLoadAddressLikeArgument(source_address, arg, 0)) {
					throw InternalError("Win64 indirect aggregate argument has no source storage");
				}
				for (int byte = 0; byte < copy_size;) {
					const int remaining = copy_size - byte;
					const int chunk = remaining >= 4 ? 4 : remaining >= 2 ? 2 : 1;
					emitMovFromMemory(copy_register, source_address, byte, chunk);
					emitStoreToMemory(textSectionData, copy_register, X64Register::RSP, offset + byte, chunk);
					byte += chunk;
				}
				regAlloc.release(source_address);
			}
			regAlloc.release(copy_register);
		}
	}
	return offsets;
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::emitWin64ArgumentCopyAddress(X64Register target_reg, std::span<const int32_t> offsets, size_t index) {
	if (offsets.empty() || offsets[index] == 0) {
		return false;
	}
	const auto lea = generateLeaFromBase(target_reg, X64Register::RSP, offsets[index]);
	textSectionData.insert(textSectionData.end(), lea.op_codes.begin(), lea.op_codes.begin() + lea.size_in_bytes);
	return true;
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::emitWin64ArgumentCopyToStack(std::span<const int32_t> offsets, size_t index, int stack_offset) {
	if (offsets.empty() || offsets[index] == 0) {
		return false;
	}
	const X64Register temp_reg = allocateRegisterWithSpilling();
	emitWin64ArgumentCopyAddress(temp_reg, offsets, index);
	emitStoreToRSP(textSectionData, temp_reg, stack_offset);
	regAlloc.release(temp_reg);
	return true;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitIntegerOrAggregateReturnValue(
	TypeIndex type_index, SizeInBits size_in_bits,
	int32_t frame_offset, std::optional<X64Register> live_value_register) {
	if (current_function_returns_reference_ || current_function_returns_pointer_) {
		// A reference (T& / T&&) or pointer (T*) return is an address, never a
		// by-value aggregate. It occupies a single 64-bit pointer in RAX, so bypass
		// SysV/struct classification entirely (classifying the pointee struct — e.g.
		// a covariant Derived* / Derived& — would otherwise misfire as MEMORY-class
		// and abort the whole function body).
		if (live_value_register.has_value()) {
			if (*live_value_register != X64Register::RAX) {
				spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
				auto move_to_rax = regAlloc.get_reg_reg_move_op_code(
					X64Register::RAX, *live_value_register, 8);
				logAsmEmit("emitIntegerOrAggregateReturnValue", move_to_rax.op_codes.data(), move_to_rax.size_in_bytes);
				textSectionData.insert(textSectionData.end(), move_to_rax.op_codes.begin(),
								   move_to_rax.op_codes.begin() + move_to_rax.size_in_bytes);
			}
			return;
		}
		spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
		emitMovFromFrameBySize(X64Register::RAX, frame_offset, 64);
		return;
	}
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
		if (isIrStructType(toIrType(type_index.category())) && size_in_bits.value > 0) {
			const SysVAbiValueLayout layout = TargetABI::classifySysVValue(
				type_index, size_in_bits, /*pointer_depth=*/0, /*is_reference=*/false);
			// x87 aggregate returns stay on the legacy direct-return path until the
			// backend models the SysV X87/X87UP return register classes.
			if (!layout.contains_x87) {
				if (layout.isMemory()) {
					throw InternalError("MEMORY-class SysV aggregate reached direct return lowering");
				}
				static constexpr std::array<X64Register, 2> integer_return_regs{X64Register::RAX, X64Register::RDX};
				static constexpr std::array<X64Register, 2> sse_return_regs{X64Register::XMM0, X64Register::XMM1};
				size_t integer_index = 0;
				size_t sse_index = 0;
				for (size_t eightbyte_index = 0; eightbyte_index < layout.eightbyte_count; ++eightbyte_index) {
					const int slot_size_bits = std::min(64, size_in_bits.value - static_cast<int>(eightbyte_index * 64));
					if (layout.eightbytes[eightbyte_index] == SysVRegisterClass::Integer) {
						X64Register target_reg = integer_return_regs[integer_index++];
						spillAndInvalidateRegisterForManualOverwrite(target_reg);
						emitMovFromFrameBySize(target_reg, frame_offset + static_cast<int32_t>(eightbyte_index * 8), slot_size_bits);
					} else if (layout.eightbytes[eightbyte_index] == SysVRegisterClass::Sse) {
						X64Register target_reg = sse_return_regs[sse_index++];
						spillAndInvalidateRegisterForManualOverwrite(target_reg);
						emitFloatMovFromFrame(target_reg, frame_offset + static_cast<int32_t>(eightbyte_index * 8), slot_size_bits <= 32);
					} else if (layout.eightbytes[eightbyte_index] == SysVRegisterClass::None) {
						continue;
					} else {
						throw InternalError("Unsupported SysV aggregate return register class");
					}
				}
				return;
			}
		}
	}

	if (live_value_register.has_value()) {
		if (*live_value_register != X64Register::RAX) {
			spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
			auto move_to_rax = regAlloc.get_reg_reg_move_op_code(
				X64Register::RAX, *live_value_register, size_in_bits.value / 8);
			logAsmEmit("emitIntegerOrAggregateReturnValue", move_to_rax.op_codes.data(), move_to_rax.size_in_bytes);
			textSectionData.insert(textSectionData.end(), move_to_rax.op_codes.begin(),
							   move_to_rax.op_codes.begin() + move_to_rax.size_in_bytes);
		}
		return;
	}

	spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
	emitMovFromFrameBySize(X64Register::RAX, frame_offset, size_in_bits.value);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitStoreReturnValue(
	TypeIndex type_index, SizeInBits size_in_bits, int32_t frame_offset) {
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
		if (isIrStructType(toIrType(type_index.category())) && size_in_bits.value > 0) {
			const SysVAbiValueLayout layout = TargetABI::classifySysVValue(
				type_index, size_in_bits, /*pointer_depth=*/0, /*is_reference=*/false);
			// Keep caller result materialization paired with the callee x87 path above.
			if (!layout.contains_x87) {
				if (layout.isMemory()) {
					throw InternalError("MEMORY-class SysV aggregate reached direct call-result lowering");
				}
				static constexpr std::array<X64Register, 2> integer_return_regs{X64Register::RAX, X64Register::RDX};
				static constexpr std::array<X64Register, 2> sse_return_regs{X64Register::XMM0, X64Register::XMM1};
				size_t integer_index = 0;
				size_t sse_index = 0;
				for (size_t eightbyte_index = 0; eightbyte_index < layout.eightbyte_count; ++eightbyte_index) {
					const int slot_size_bits = std::min(64, size_in_bits.value - static_cast<int>(eightbyte_index * 64));
					if (layout.eightbytes[eightbyte_index] == SysVRegisterClass::Integer) {
						emitMovToFrameBySize(integer_return_regs[integer_index++],
							frame_offset + static_cast<int32_t>(eightbyte_index * 8), slot_size_bits);
					} else if (layout.eightbytes[eightbyte_index] == SysVRegisterClass::Sse) {
						emitFloatMovToFrame(sse_return_regs[sse_index++],
							frame_offset + static_cast<int32_t>(eightbyte_index * 8), slot_size_bits <= 32);
					} else if (layout.eightbytes[eightbyte_index] == SysVRegisterClass::None) {
						continue;
					} else {
						throw InternalError("Unsupported SysV aggregate call-result register class");
					}
				}
				return;
			}
		}
	}
	emitMovToFrameSized(
		SizedRegister{X64Register::RAX, 64, false},
		SizedStackSlot{frame_offset, size_in_bits.value, isSignedType(type_index.category())});
}

template <class TWriterClass>
int32_t IrToObjConverter<TWriterClass>::getVariableOffsetOrThrow(StringHandle var_handle, std::string_view context) const {
	const VariableInfo* var_info = findVariableInfo(var_handle);
	if (!var_info) {
		throw InternalError(std::string(context) + ": variable not found in variables map: " + std::string(StringTable::getStringView(var_handle)));
	}
	return var_info->offset;
}

template <class TWriterClass>
int32_t IrToObjConverter<TWriterClass>::getVariableOffsetOrThrow(LocalVarId id, std::string_view context) const {
	const VariableInfo* var_info = findVariableInfo(id);
	if (!var_info) {
		throw InternalError(std::string(context) + ": local id not found in frame table: #" + std::to_string(id.value));
	}
	return var_info->offset;
}

template <class TWriterClass>
int32_t IrToObjConverter<TWriterClass>::getVariableOffsetOrThrow(VariableKey key, std::string_view context) const {
	if (const auto* id = std::get_if<LocalVarId>(&key)) {
		return getVariableOffsetOrThrow(*id, context);
	}
	return getVariableOffsetOrThrow(std::get<StringHandle>(key), context);
}

template <class TWriterClass>
int IrToObjConverter<TWriterClass>::resolveTypedValueFrameOffset(const TypedValue& arg) {
	if (const auto* string_ptr = std::get_if<StringHandle>(&arg.value)) {
		return getVariableOffsetOrThrow(*string_ptr, "resolveTypedValueFrameOffset");
	} else if (const auto* local_id = std::get_if<LocalVarId>(&arg.value)) {
		return getVariableOffsetOrThrow(*local_id, "resolveTypedValueFrameOffset");
	} else if (const auto* temp_var_ptr = std::get_if<TempVar>(&arg.value)) {
		return getStackOffsetFromTempVar(*temp_var_ptr);
	}
	return 0;
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::emitGlobalOperandAddress(X64Register target_reg, const TypedValue& arg, int32_t address_adjustment) {
	const auto* global_name = std::get_if<StringHandle>(&arg.value);
	if (global_name == nullptr || findVariableInfo(*global_name) != nullptr) {
		return false;
	}
	const bool load_pointer = arg.pointer_depth.value > 0 && !arg.is_reference();
	const uint32_t reloc_offset = load_pointer
		? emitMovRipRelative(target_reg, 64)
		: emitLeaRipRelative(target_reg);
	pending_global_relocations_.push_back({reloc_offset, *global_name, IMAGE_REL_AMD64_REL32});
	if (address_adjustment != 0) {
		emitAddRegImm32(textSectionData, target_reg, address_adjustment);
	}
	return true;
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::emitGlobalScalarLoad(X64Register target_reg, const TypedValue& arg) {
	const auto* global_name = std::get_if<StringHandle>(&arg.value);
	if (global_name == nullptr || findVariableInfo(*global_name) != nullptr) {
		return false;
	}
	const bool is_float_load = isIrFloatingPointType(arg.effectiveIrType()) &&
		arg.pointer_depth.value == 0 && !arg.is_reference();
	if (is_float_load) {
		const uint32_t reloc_offset = emitFloatMovRipRelative(target_reg, arg.effectiveIrType() == IrType::Float);
		pending_global_relocations_.push_back({reloc_offset, *global_name, IMAGE_REL_AMD64_REL32});
	} else {
		// A Win64 small aggregate carries its bytes in one integer register.
		const int load_bits = std::max(1, std::min(64, arg.size_in_bits.value));
		const uint32_t reloc_offset = emitMovRipRelative(target_reg, load_bits);
		pending_global_relocations_.push_back({reloc_offset, *global_name, IMAGE_REL_AMD64_REL32});
		regAlloc.flushSingleDirtyRegister(target_reg);
	}
	return true;
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::emitLoadAddressLikeArgument(X64Register target_reg, const TypedValue& arg, int32_t address_adjustment) {
	if (std::holds_alternative<StringHandle>(arg.value) || std::holds_alternative<LocalVarId>(arg.value)) {
		const VariableKey var_key = variableKeyOf(arg.value).value();
		const VariableInfo* var_info = findVariableInfo(var_key);
		if (!var_info) {
			return emitGlobalOperandAddress(target_reg, arg, address_adjustment);
		}
		int32_t var_offset = var_info->offset;
		auto ref_info = getIndirectStackInfo(var_offset);
		const bool should_load_from_frame =
			(arg.pointer_depth.is_pointer() && !arg.is_reference()) || ref_info.has_value();
		if (should_load_from_frame) {
			emitMovFromFrame(target_reg, var_offset);
			if (address_adjustment != 0) {
				emitAddRegImm32(textSectionData, target_reg, address_adjustment);
			}
		} else {
			emitLeaFromFrame(target_reg, var_offset + address_adjustment);
		}
		return true;
	}

	if (std::holds_alternative<TempVar>(arg.value)) {
		TempVar temp_var = std::get<TempVar>(arg.value);
		int32_t var_offset = getStackOffsetFromTempVar(temp_var, arg.size_in_bits.value);
		auto ref_info = getIndirectStackInfo(var_offset);
		if (!ref_info.has_value() && arg.size_in_bits != SizeInBits{64}) {
			int32_t pointer_source_offset = getStackOffsetFromTempVar(temp_var, 64);
			if (pointer_source_offset != var_offset) {
				auto pointer_ref_info = getIndirectStackInfo(pointer_source_offset);
				if (pointer_ref_info.has_value()) {
					var_offset = pointer_source_offset;
					ref_info = pointer_ref_info;
				}
			}
		}
		// Lowered lvalues such as *ptr already carry the object address. A
		// pointer copy need not have indirect-stack metadata, so honor the IR
		// storage discriminator instead of taking the address of its slot.
		if (arg.storage == ValueStorage::ContainsAddress || ref_info.has_value()) {
			emitMovFromFrame(target_reg, var_offset);
			if (address_adjustment != 0) {
				emitAddRegImm32(textSectionData, target_reg, address_adjustment);
			}
		} else {
			emitLeaFromFrame(target_reg, var_offset + address_adjustment);
		}
		return true;
	}

	return false;
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::isImmediateAggregateValue(const TypedValue& arg) const {
	// A by-value aggregate whose whole payload was constant-folded to a scalar (e.g.
	// Source(38) collapsed to its single INTEGER member) has no addressable frame slot.
	return !std::holds_alternative<StringHandle>(arg.value) &&
		!std::holds_alternative<TempVar>(arg.value) &&
		!std::holds_alternative<LocalVarId>(arg.value);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::materializeImmediateAggregateEightbyteInGpr(
	const TypedValue& arg, X64Register target_reg) {
	if (const auto* imm = std::get_if<unsigned long long>(&arg.value)) {
		if (arg.size_in_bits == SizeInBits{32}) {
			emitMovImm32(target_reg, static_cast<uint32_t>(*imm));
		} else {
			emitMovImm64(target_reg, *imm);
		}
		return;
	}
	if (const auto* dbl = std::get_if<double>(&arg.value)) {
		uint64_t bits;
		if (arg.effectiveIrType() == IrType::Float) {
			float float_val = static_cast<float>(*dbl);
			uint32_t float_bits;
			std::memcpy(&float_bits, &float_val, sizeof(float_bits));
			bits = float_bits;
		} else {
			std::memcpy(&bits, dbl, sizeof(bits));
		}
		emitMovImm64(target_reg, bits);
		return;
	}
	throw InternalError("Unsupported immediate value kind for by-value aggregate argument");
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitAggregateToStack(const TypedValue& arg, int stack_offset) {
	if (isImmediateAggregateValue(arg)) {
		// Single-eightbyte constant aggregate: materialize the scalar and store it.
		if (arg.size_in_bits.value > 64) {
			throw InternalError("Constant aggregate wider than one eightbyte lacks addressable storage");
		}
		X64Register temp_reg = allocateRegisterWithSpilling();
		materializeImmediateAggregateEightbyteInGpr(arg, temp_reg);
		emitStoreToRSP(textSectionData, temp_reg, stack_offset);
		regAlloc.release(temp_reg);
		return;
	}
	int src_offset = 0;
	const auto* global_name = std::get_if<StringHandle>(&arg.value);
	const bool global_source = global_name != nullptr && findVariableInfo(*global_name) == nullptr;
	std::optional<X64Register> global_source_reg;
	if (global_source) {
		global_source_reg = allocateRegisterWithSpilling();
		const uint32_t reloc_offset = emitLeaRipRelative(*global_source_reg);
		pending_global_relocations_.push_back({reloc_offset, *global_name, IMAGE_REL_AMD64_REL32});
	} else {
		src_offset = resolveTypedValueFrameOffset(arg);
	}
	const size_t slot_count = static_cast<size_t>((arg.size_in_bits.value + 63) / 64);
	for (size_t slot_index = 0; slot_index < slot_count; ++slot_index) {
		X64Register temp_reg = allocateRegisterWithSpilling();
		const int slot_size_bits = std::min(64, arg.size_in_bits.value - static_cast<int>(slot_index * 64));
		if (global_source) {
			emitMovFromMemory(temp_reg, *global_source_reg, static_cast<int32_t>(slot_index * 8),
				static_cast<size_t>((slot_size_bits + 7) / 8));
		} else {
			emitMovFromFrameBySize(temp_reg, src_offset + static_cast<int>(slot_index * 8), slot_size_bits);
		}
		emitStoreToRSP(textSectionData, temp_reg, stack_offset + static_cast<int>(slot_index * 8));
		regAlloc.release(temp_reg);
	}
	if (global_source_reg.has_value()) {
		regAlloc.release(*global_source_reg);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitSysVAggregateToRegisters(
	const TypedValue& arg, const SysVAbiValueLayout& layout,
	size_t& int_reg_index, size_t& sse_reg_index) {
	if (isImmediateAggregateValue(arg)) {
		// Constant-folded single-eightbyte aggregate: place the scalar directly in
		// its ABI register rather than loading from a nonexistent frame slot.
		if (layout.eightbyte_count != 1) {
			throw InternalError("Constant aggregate spanning multiple eightbytes lacks addressable storage");
		}
		if (layout.eightbytes[0] == SysVRegisterClass::Integer) {
			X64Register target_reg = getIntParamReg<TWriterClass>(int_reg_index++);
			materializeImmediateAggregateEightbyteInGpr(arg, target_reg);
		} else if (layout.eightbytes[0] == SysVRegisterClass::Sse) {
			X64Register temp_gpr = allocateRegisterWithSpilling();
			materializeImmediateAggregateEightbyteInGpr(arg, temp_gpr);
			X64Register target_reg = getFloatParamReg<TWriterClass>(sse_reg_index++);
			emitMovqGprToXmm(temp_gpr, target_reg);
			regAlloc.release(temp_gpr);
		} else if (layout.eightbytes[0] == SysVRegisterClass::None) {
			// Padding-only eightbyte: no register content to materialize.
			return;
		} else {
			throw InternalError("Unsupported SysV constant aggregate argument register class");
		}
		return;
	}
	int src_offset = 0;
	const auto* global_name = std::get_if<StringHandle>(&arg.value);
	const bool global_source = global_name != nullptr && findVariableInfo(*global_name) == nullptr;
	std::optional<X64Register> global_source_reg;
	if (global_source) {
		global_source_reg = allocateRegisterWithSpilling();
		const uint32_t reloc_offset = emitLeaRipRelative(*global_source_reg);
		pending_global_relocations_.push_back({reloc_offset, *global_name, IMAGE_REL_AMD64_REL32});
	} else {
		src_offset = resolveTypedValueFrameOffset(arg);
	}
	for (size_t eightbyte_index = 0; eightbyte_index < layout.eightbyte_count; ++eightbyte_index) {
		const int slot_size_bits = std::min(64, arg.size_in_bits.value - static_cast<int>(eightbyte_index * 64));
		const size_t slot_size_bytes = static_cast<size_t>((slot_size_bits + 7) / 8);
		if (layout.eightbytes[eightbyte_index] == SysVRegisterClass::Integer) {
			X64Register target_reg = getIntParamReg<TWriterClass>(int_reg_index++);
			if (global_source) {
				emitMovFromMemory(target_reg, *global_source_reg, static_cast<int32_t>(eightbyte_index * 8), slot_size_bytes);
			} else {
				emitMovFromFrameBySize(target_reg, src_offset + static_cast<int>(eightbyte_index * 8), slot_size_bits);
			}
		} else if (layout.eightbytes[eightbyte_index] == SysVRegisterClass::Sse) {
			X64Register target_reg = getFloatParamReg<TWriterClass>(sse_reg_index++);
			if (global_source) {
				X64Register temp_reg = allocateRegisterWithSpilling();
				emitMovFromMemory(temp_reg, *global_source_reg, static_cast<int32_t>(eightbyte_index * 8), slot_size_bytes);
				emitMovqGprToXmm(temp_reg, target_reg);
				regAlloc.release(temp_reg);
			} else {
				emitFloatMovFromFrame(target_reg, src_offset + static_cast<int>(eightbyte_index * 8), slot_size_bits <= 32);
			}
		} else if (layout.eightbytes[eightbyte_index] == SysVRegisterClass::None) {
			continue;
		} else {
			throw InternalError("Unsupported SysV aggregate argument register class");
		}
	}
	if (global_source_reg.has_value()) {
		regAlloc.release(*global_source_reg);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleFunctionCall(const IrInstruction& instruction) {
		// Use typed payload
	if (instruction.hasTypedPayload()) {
		const auto& call_op = instruction.getTypedPayload<CallOp>();

		flushAllDirtyRegisters();

			// Return storage size is published by call IR; valueless void calls have no result slot.
		int return_size_bits = call_op.return_size_in_bits.value;
		const bool returns_valueless_void = call_op.returnsValuelessVoid();
		if (!returns_valueless_void && return_size_bits <= 0) {
			throw InternalError("CallOp is missing its return storage size");
		}

		int result_offset = 0;
		if (!returns_valueless_void) {
			if (call_op.result_to_hidden_return_slot) {
				// The callee constructs directly in our own hidden return slot; no
				// local result object is required.
			} else {
				result_offset = call_op.result_destination.has_value() ? getVariableOffsetOrThrow(*call_op.result_destination, "call result destination")
					: getStackOffsetFromTempVar(call_op.result);
			}
		}

			// Platform-specific format check for ABI differences
		constexpr bool is_coff_format = !std::is_same_v<TWriterClass, ElfFileWriter>;

			// For functions returning struct by value, prepare hidden return parameter
			// The return slot address will be passed as the first argument
		int param_shift = 0;	 // Tracks how many parameters to shift (for hidden return param)
		if (call_op.usesReturnSlot()) {
			param_shift = 1;	 // Regular parameters shift by 1 to make room for hidden return param

			FLASH_LOG_FORMAT(Codegen, Debug,
							 "Function call uses return slot - will pass address of temp_{} in first parameter register",
							 call_op.result.var_number);
		}
		const auto win64_copies = emitWin64SmallIndirectArgumentCopies(call_op.args, param_shift);

			// IMPORTANT: Process stack arguments (beyond register count) FIRST, before loading register arguments.
			// To prevent loadTypedValueIntoRegister from clobbering parameter registers,
			// we reserve all parameter registers before processing stack arguments.
			// Platform-specific: Windows has 4 int regs, Linux has 6 int regs
		size_t max_int_regs = getMaxIntParamRegs<TWriterClass>();
		size_t max_float_regs = getMaxFloatParamRegs<TWriterClass>();
		size_t shadow_space = getShadowSpaceSize<TWriterClass>();

			// Reserve parameter registers to prevent them from being allocated as temporaries
			// Only reserve registers that aren't already allocated
		std::vector<X64Register> reserved_regs;
		for (size_t i = 0; i < max_int_regs; ++i) {
			X64Register reg = getIntParamReg<TWriterClass>(i);
			if (!regAlloc.is_allocated(reg)) {
				regAlloc.allocateSpecific(reg, -1);	// Reserve with dummy offset
				reserved_regs.push_back(reg);
			}
		}

			// Process overflow arguments before loading the long-lived parameter registers.
			// Win64 assigns one absolute position to every scalar argument. SysV keeps
			// independent integer and SSE register banks.
		size_t temp_int_idx = param_shift;  // Account for hidden return param (same as second pass)
		size_t temp_float_idx = 0;
		size_t stack_arg_count = 0;

		for (size_t i = 0; i < call_op.args.size(); ++i) {
			const auto& arg = call_op.args[i];
				// Reference arguments (including rvalue references) are passed as pointers,
				// so they should use integer registers, not floating-point registers
			bool is_float_arg = isIrFloatingPointType(arg.effectiveIrType()) &&
				!arg.pointer_depth.is_pointer() && !arg.is_reference();
			bool promote_vararg_float = call_op.is_variadic &&
										i >= call_op.fixed_argument_count &&
										arg.effectiveIrType() == IrType::Float;
			const std::optional<SysVAbiValueLayout> sysv_aggregate = classifySysVAggregate(arg);

				// Determine if this argument goes on stack (overflows register file)
			bool goes_on_stack = false;
			if (is_coff_format) {
				const size_t position = i + static_cast<size_t>(param_shift);
				goes_on_stack = position >= WIN64_INT_PARAM_REGS.size();
			} else if (sysv_aggregate.has_value()) {
				const size_t integer_register_count = sysv_aggregate->integerRegisterCount();
				const size_t sse_register_count = sysv_aggregate->sseRegisterCount();
				if (sysv_aggregate->isMemory() ||
					temp_int_idx + integer_register_count > max_int_regs ||
					temp_float_idx + sse_register_count > max_float_regs) {
					goes_on_stack = true;
				} else {
					temp_int_idx += integer_register_count;
					temp_float_idx += sse_register_count;
				}
			} else {
				if (is_float_arg) {
					if (temp_float_idx >= max_float_regs) {
						goes_on_stack = true;
					}
					temp_float_idx++;
				} else {
					if (temp_int_idx + 1 > max_int_regs) {
						goes_on_stack = true;
					}
					temp_int_idx++;
				}
			}

			if (goes_on_stack) {
				const int stack_offset = is_coff_format
											 ? static_cast<int>(getWin64CallerOverflowOffset(
												   i + static_cast<size_t>(param_shift)))
											 : static_cast<int>(shadow_space + stack_arg_count * 8);

					// Determine if this stack argument needs to pass an address instead of its value.
					// For SysV variadic two-register structs, pass bytes directly (not a pointer) —
					// the callee's va_arg reads from the overflow area by value.
				if (emitWin64ArgumentCopyToStack(win64_copies, i, stack_offset)) {
					++stack_arg_count;
					continue;
				}
				bool stack_pass_address = arg.is_reference() || shouldPassStructByAddress(arg);

				if (stack_pass_address) {
						// Store address of the argument on the stack
					X64Register temp_reg = allocateRegisterWithSpilling();
					if (!emitLoadAddressLikeArgument(temp_reg, arg)) {
						throw InternalError("Stack call argument marked pass-by-address is not addressable");
					}
					emitStoreToRSP(textSectionData, temp_reg, stack_offset);
					regAlloc.release(temp_reg);
					stack_arg_count++;
				} else if (is_float_arg) {
						// For floating-point arguments, load into XMM register and store with float instruction
					X64Register temp_xmm = allocateXMMRegisterWithSpilling();

						// Load the float value into XMM register
					if (std::holds_alternative<double>(arg.value)) {
							// Handle floating-point literal
						double float_value = std::get<double>(arg.value);
						uint64_t bits;
						if (arg.effectiveIrType() == IrType::Float && !promote_vararg_float) {
							float float_val = static_cast<float>(float_value);
							uint32_t float_bits;
							std::memcpy(&float_bits, &float_val, sizeof(float_bits));
							bits = float_bits;
						} else {
							std::memcpy(&bits, &float_value, sizeof(bits));
						}

							// Load bit pattern into temp GPR first
						X64Register temp_gpr = allocateRegisterWithSpilling();
						emitMovImm64(temp_gpr, bits);

							// Move from GPR to XMM register
						emitMovqGprToXmm(temp_gpr, temp_xmm);

						regAlloc.release(temp_gpr);
					} else if (const auto* temp_var = std::get_if<TempVar>(&arg.value)) {
						int var_offset = getStackOffsetFromTempVar(*temp_var);
						bool is_float = (arg.effectiveIrType() == IrType::Float);
						emitFloatMovFromFrame(temp_xmm, var_offset, is_float);
						if (promote_vararg_float) {
							emitCvtss2sd(temp_xmm, temp_xmm);
						}
					} else if (const std::optional<VariableKey> arg_key = variableKeyOf(arg.value); arg_key.has_value()) {
						int var_offset = getVariableOffsetOrThrow(*arg_key, "handleFunctionCall stack float arg");
						bool is_float = (arg.effectiveIrType() == IrType::Float);
						emitFloatMovFromFrame(temp_xmm, var_offset, is_float);
						if (promote_vararg_float) {
							emitCvtss2sd(temp_xmm, temp_xmm);
						}
					}

						// Store XMM register to stack using float store instruction
					bool is_float = (arg.effectiveIrType() == IrType::Float) && !promote_vararg_float;
					emitFloatStoreToRSP(textSectionData, temp_xmm, stack_offset, is_float);

					regAlloc.release(temp_xmm);
					stack_arg_count++;
				} else if (sysv_aggregate.has_value()) {
					emitAggregateToStack(arg, stack_offset);
					stack_arg_count += static_cast<size_t>((arg.size_in_bits.value + 63) / 64);
				} else {
						// For integer arguments, use the existing code path
					X64Register temp_reg = loadTypedValueIntoRegister(arg);
					emitStoreToRSP(textSectionData, temp_reg, stack_offset);
					regAlloc.release(temp_reg);
					stack_arg_count++;
				}
			}
		}

			// Release reserved parameter registers now that stack arguments are processed
		for (X64Register reg : reserved_regs) {
			regAlloc.release(reg);
		}

			// Now process register arguments. SysV uses separate counters; Win64
			// selects the register from the argument's absolute position.
		size_t int_reg_index = param_shift;	// Start at param_shift if hidden return param present
		size_t float_reg_index = 0;

		for (size_t i = 0; i < call_op.args.size(); ++i) {
			const auto& arg = call_op.args[i];

				// Determine if this is a floating-point argument
				// Reference arguments (including rvalue references) are passed as pointers (addresses),
				// so they should use integer registers regardless of the underlying type
			bool is_float_arg = isIrFloatingPointType(arg.effectiveIrType()) &&
				!arg.pointer_depth.is_pointer() && !arg.is_reference();
			bool promote_vararg_float = call_op.is_variadic &&
										i >= call_op.fixed_argument_count &&
										arg.effectiveIrType() == IrType::Float;
			const std::optional<SysVAbiValueLayout> sysv_aggregate = classifySysVAggregate(arg);

			bool use_register = false;
			if (is_coff_format) {
				use_register = i + static_cast<size_t>(param_shift) < WIN64_INT_PARAM_REGS.size();
			} else if (sysv_aggregate.has_value()) {
				use_register = !sysv_aggregate->isMemory() &&
					int_reg_index + sysv_aggregate->integerRegisterCount() <= max_int_regs &&
					float_reg_index + sysv_aggregate->sseRegisterCount() <= max_float_regs;
			} else if (is_float_arg) {
				if (float_reg_index < max_float_regs) {
					use_register = true;
				}
			} else {
				if (int_reg_index + 1 <= max_int_regs) {
					use_register = true;
				}
			}

				// Skip arguments that go on stack (already handled)
			if (!use_register) {
				if (is_coff_format) {
					continue;
				}
				if (sysv_aggregate.has_value()) {
					// SysV reverts tentative aggregate register assignments when either
					// register bank lacks room, so later arguments may still use them.
				} else if (is_float_arg)
					float_reg_index++;
				else {
					int_reg_index++;
				}
				continue;
			}

			if (sysv_aggregate.has_value()) {
				emitSysVAggregateToRegisters(arg, *sysv_aggregate, int_reg_index, float_reg_index);
				continue;
			}

			X64Register target_reg;
			if (is_coff_format) {
				const size_t position = i + static_cast<size_t>(param_shift);
				const Win64ScalarArgumentClass argument_class =
					is_float_arg ? Win64ScalarArgumentClass::FloatingPoint
								 : Win64ScalarArgumentClass::Integer;
				target_reg = getWin64ScalarArgumentRegister(position, argument_class);
			} else {
				target_reg = is_float_arg
								 ? getFloatParamReg<TWriterClass>(float_reg_index++)
								 : getIntParamReg<TWriterClass>(int_reg_index++);
			}

			if (emitWin64ArgumentCopyAddress(target_reg, win64_copies, i)) {
				continue;
			}
				// Special handling for passing addresses (this pointer or indirect records)
				// For member functions: first arg is always "this" pointer (pass address)
				// System V AMD64 ABI (Linux):
				//   - Structs ≤8 bytes: pass by value in one register
				//   - Structs 9-16 bytes (all calls): pass by value in TWO consecutive integer registers
				//   - Structs >16 bytes: pass by pointer
				// x64 Windows ABI:
				//   - Structs of 1, 2, 4, or 8 bytes: pass by value in one register
				//   - All other structs: pass by pointer
			bool should_pass_address = false;
			if (call_op.is_member_function && i == 0) {
					// First argument of member function is always "this" pointer
				should_pass_address = true;
			} else if (arg.is_reference()) {
					// Parameter is explicitly a reference - always pass by address
				should_pass_address = true;
			} else if (shouldPassStructByAddress(arg)) {
				should_pass_address = true;
			}

			if (should_pass_address &&
				(std::holds_alternative<StringHandle>(arg.value) ||
				 std::holds_alternative<LocalVarId>(arg.value))) {
				if (!emitLoadAddressLikeArgument(target_reg, arg)) {
					throw InternalError("Register call argument marked pass-by-address is not addressable");
				}
				continue;
			}

			auto isTempPointerValuedThisArg = [&](const TypedValue& typed_arg) {
				return call_op.is_member_function &&
					i == 0 &&
					typed_arg.pointer_depth.is_pointer() &&
					!typed_arg.is_reference() &&
					typed_arg.storage == ValueStorage::ContainsAddress;
			};

				// Handle TempVar arguments that should pass an address (e.g., constructor calls passed to rvalue reference params)
			if (should_pass_address && std::holds_alternative<TempVar>(arg.value)) {
				if (isTempPointerValuedThisArg(arg)) {
					int var_offset = getStackOffsetFromTempVar(std::get<TempVar>(arg.value), POINTER_SIZE_BITS);
					emitMovFromFrame(target_reg, var_offset);
					continue;
				}
				// If the TempVar already holds a pointer/address (e.g. from `assign %t = %this`),
				// use mov to load its value rather than lea to take its address again.
				{
					int var_offset = getStackOffsetFromTempVar(std::get<TempVar>(arg.value));
					auto ref_info = getIndirectStackInfo(var_offset);
					if (ref_info.has_value() && ref_info->holds_address_only) {
						emitMovFromFrame(target_reg, var_offset);
						continue;
					}
				}
				if (!emitLoadAddressLikeArgument(target_reg, arg)) {
					throw InternalError("Register call TempVar marked pass-by-address is not addressable");
				}
				continue;
			}

				// Handle floating-point immediate values (double literals)
			if (is_float_arg && std::holds_alternative<double>(arg.value)) {
					// Load floating-point literal into XMM register
				double float_value = std::get<double>(arg.value);

					// For float (32-bit), we need to convert the double to float first
				uint64_t bits;
				if (arg.effectiveIrType() == IrType::Float && !promote_vararg_float) {
					float float_val = static_cast<float>(float_value);
					uint32_t float_bits;
					std::memcpy(&float_bits, &float_val, sizeof(float_bits));
					bits = float_bits; // Zero-extend to 64-bit
				} else {
					std::memcpy(&bits, &float_value, sizeof(bits));
				}

					// Allocate a temporary GPR for the bit pattern
				X64Register temp_gpr = allocateRegisterWithSpilling();

					// Load bit pattern into temp GPR
				emitMovImm64(temp_gpr, bits);

					// movq xmm, r64 (66 REX.W 0F 6E /r) - move from GPR to XMM
				textSectionData.push_back(0x66);
				uint8_t xmm_idx = xmm_modrm_bits(target_reg);
				uint8_t rex_movq = 0x48;	 // REX.W
				if (xmm_idx >= 8) {
					rex_movq |= 0x04; // REX.R for XMM8-XMM15 destination
				}
				if (static_cast<uint8_t>(temp_gpr) >= static_cast<uint8_t>(X64Register::R8)) {
					rex_movq |= 0x01; // REX.B for source GPR
				}
				textSectionData.push_back(rex_movq);
				textSectionData.push_back(0x0F);
				textSectionData.push_back(0x6E);
				uint8_t modrm_movq = 0xC0 + ((xmm_idx & 0x07) << 3) + (static_cast<uint8_t>(temp_gpr) & 0x07);
				textSectionData.push_back(modrm_movq);

					// For varargs functions, Windows x64 requires copying XMM value to the
					// corresponding integer register at the same position (for shadow-space homing).
					// System V AMD64 does NOT require this - floats stay in XMM registers only.
					// Use position = i + param_shift for the correct integer register slot.
				if (call_op.is_variadic && (i + param_shift) < max_int_regs && is_coff_format) {
					emitMovqXmmToGpr(target_reg, getIntParamReg<TWriterClass>(i + param_shift));
				}

					// Release the temporary GPR
				regAlloc.release(temp_gpr);
				continue;
			}

				// Load value into target register
			if (std::holds_alternative<unsigned long long>(arg.value)) {
					// Load immediate directly into target register
				unsigned long long value = std::get<unsigned long long>(arg.value);
					// Use 32-bit mov for 32-bit arguments (automatically zero-extends to 64-bit)
					// This ensures proper handling of signed 32-bit values like -1
				if (arg.size_in_bits == SizeInBits{32}) {
						// Cast to uint32_t truncates to lower 32 bits (intended behavior)
						// For signed values like -1 (0xFFFFFFFFFFFFFFFF), this gives 0xFFFFFFFF
					emitMovImm32(target_reg, static_cast<uint32_t>(value));
				} else {
					emitMovImm64(target_reg, value);
				}
			} else if (std::holds_alternative<TempVar>(arg.value)) {
					// Load from stack
				const auto& temp_var = std::get<TempVar>(arg.value);
				int var_offset = getStackOffsetFromTempVar(temp_var);
				if (is_float_arg) {
						// For floating-point, use movsd/movss into XMM register
					bool is_float = (arg.effectiveIrType() == IrType::Float);
					emitFloatMovFromFrame(target_reg, var_offset, is_float);

					// For varargs: floats must be promoted to double (C standard)
					if (promote_vararg_float) {
						emitCvtss2sd(target_reg, target_reg);
					}

						// For varargs: also copy to corresponding INT register (Windows x64 only)
						// System V AMD64 ABI does NOT require this
					if (call_op.is_variadic && (i + param_shift) < max_int_regs && is_coff_format) {
						emitMovqXmmToGpr(target_reg, getIntParamReg<TWriterClass>(i + param_shift));
					}
				} else {
						// Use size-aware load: source (stack slot) -> destination (register)
						// Both sizes are explicit for clarity
					emitMovFromFrameSized(
						SizedRegister{target_reg, 64, false},  // dest: always load into 64-bit register
						SizedStackSlot{var_offset, arg.size_in_bits.value, isSignedType(arg.category())}	 // source: sized stack slot
					);
					regAlloc.flushSingleDirtyRegister(target_reg);
				}
			} else if (const std::optional<VariableKey> arg_key = variableKeyOf(arg.value); arg_key.has_value()) {
					// Load variable
				if (findVariableInfo(*arg_key) == nullptr && emitGlobalScalarLoad(target_reg, arg)) {
					continue;
				}
				int var_offset = getVariableOffsetOrThrow(*arg_key, "handleFunctionCall register arg");
				if (is_float_arg) {
						// For floating-point, use movsd/movss into XMM register
					bool is_float = (arg.effectiveIrType() == IrType::Float);
					emitFloatMovFromFrame(target_reg, var_offset, is_float);

					// For varargs: floats must be promoted to double (C standard)
					if (promote_vararg_float) {
						emitCvtss2sd(target_reg, target_reg);
					}

						// For varargs: also copy to corresponding INT register (Windows x64 only)
						// System V AMD64 ABI does NOT require this
					if (call_op.is_variadic && (i + param_shift) < max_int_regs && is_coff_format) {
						emitMovqXmmToGpr(target_reg, getIntParamReg<TWriterClass>(i + param_shift));
					}
				} else {
						// Use size-aware load: source (stack slot) -> destination (register)
					emitMovFromFrameSized(
						SizedRegister{target_reg, 64, false},  // dest: always load into 64-bit register
						SizedStackSlot{var_offset, arg.size_in_bits.value, isSignedType(arg.category())}	 // source: sized stack slot
					);
					regAlloc.flushSingleDirtyRegister(target_reg);
				}
			}
		}

			// For varargs functions on System V AMD64, set AL to number of XMM registers actually used
		if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			if (call_op.is_variadic) {
				const size_t xmm_count = std::min(float_reg_index, max_float_regs);
					// Set AL (lower 8 bits of RAX) to the count
					// MOV AL, imm8: B0 + imm8
				textSectionData.push_back(0xB0);
				textSectionData.push_back(static_cast<uint8_t>(xmm_count));
			}
		}

			// If function uses return slot, pass the address of the result location as hidden first parameter
		if (call_op.usesReturnSlot()) {
				// Load address of return slot (result_offset) into first integer parameter register
			X64Register return_slot_reg = getIntParamReg<TWriterClass>(0);

			if (call_op.result_to_hidden_return_slot) {
				// The destination is our own hidden return slot, whose address is held
				// in the frame parameter rather than in a local object.
				auto return_slot_it = variable_scopes.back().variables.find(StringTable::getOrInternStringHandle("__return_slot"));
				if (return_slot_it == variable_scopes.back().variables.end()) {
					throw InternalError("Call forwarding into a hidden return slot has no hidden return slot");
				}
				emitMovFromFrame(return_slot_reg, return_slot_it->second.offset);
			} else {
				// LEA return_slot_reg, [RBP + result_offset]
				emitLeaFromFrame(return_slot_reg, result_offset);
			}

			FLASH_LOG_FORMAT(Codegen, Debug,
							 "Passing return slot address (offset {}) in register {} for struct return",
							 result_offset, static_cast<int>(return_slot_reg));
		}

			// Generate call instruction
		if (call_op.is_indirect_call) {
				// Indirect call: the function_name is actually the variable name holding the function pointer
				// Allocate a register using the register allocator, load the function pointer, then call through it
			StringHandle func_ptr_name = call_op.getFunctionName();
			int func_ptr_offset = getVariableOffsetOrThrow(func_ptr_name, "handleFunctionCall indirect call target");

				// Note: Both function pointers and function references are handled the same way here.
				// The reference variable holds the function address directly (function references
				// decay to function pointers, so we just load the 64-bit function address from the
				// stack location and call through it).

				// Allocate a scratch register for the indirect call
			X64Register call_reg = allocateRegisterWithSpilling();

				// Load the function pointer/reference value
			emitMovFromFrame(call_reg, func_ptr_offset);

				// Emit indirect call through the allocated register
			emitCallReg(textSectionData, call_reg);

				// Release the register after the call
			regAlloc.release(call_reg);

			FLASH_LOG_FORMAT(Codegen, Debug,
							 "Generated indirect call through {} at offset {}",
							 static_cast<int>(call_reg), func_ptr_offset);
		} else {
				// Direct call: E8 + 32-bit relative offset
			std::array<uint8_t, 5> callInst = {0xE8, 0, 0, 0, 0};
			textSectionData.insert(textSectionData.end(), callInst.begin(), callInst.end());

				// Add relocation for function name (Phase 4: Use helper)
			StringHandle func_name_handle = call_op.getFunctionName();
			std::string mangled_name(StringTable::getStringView(func_name_handle));
			writer.add_relocation(textSectionData.size() - 4, mangled_name);
		}

			// Invalidate caller-saved registers (function calls clobber them)
		regAlloc.invalidateCallerSavedRegisters();

			// Phase 5: Copy elision opportunity detection
			// Check if this is a prvalue return being used to initialize a variable
		bool is_prvalue_return = isTempVarPRValue(call_op.result);

			FLASH_LOG_FORMAT(Codegen, Debug,
							 "FunctionCall result: {} is_prvalue={}",
							 call_op.result.var_number, is_prvalue_return);

			// Store return value - RAX for integers, XMM0 for floats.
			// `const void*` is TypeCategory::Void with a 64-bit pointer size; skipping
			// that store drops the callee's RAX before the caller compares it.
		if (!returns_valueless_void && !call_op.usesReturnSlot()) {
			if (call_op.returns_reference || call_op.returns_pointer) {
				// Pointer and reference results use RAX regardless of their nominal pointee type.
				emitMovToFrameBySize(X64Register::RAX, result_offset, POINTER_SIZE_BITS);
			} else if (isFloatingPointType(call_op.return_type_index.category())) {
					// Float return value is in XMM0
				bool is_float = (call_op.return_type_index.category() == TypeCategory::Float);
				emitFloatMovToFrame(X64Register::XMM0, result_offset, is_float);
			} else {
				emitStoreReturnValue(call_op.return_type_index, SizeInBits{return_size_bits}, result_offset);
			}
		} else if (call_op.usesReturnSlot()) {
			FLASH_LOG_FORMAT(Codegen, Debug,
							 "Struct return using return slot - struct already constructed at offset {}",
							 result_offset);
		}

			// Seed current-function stack-side reference tracking for object reference
			// call results. Some later lowering paths query call-result slots by
			// offset alone, so they need the call IR to describe whether the returned
			// 64-bit value is a true object reference and what size object it refers to.
			// Function references are different: they carry a callable address and must
			// not be registered as implicitly-dereferenced object references.
		if (call_op.returns_reference && call_op.return_type_index.category() != TypeCategory::Function) {
			registerObjectReferenceCallResult(
				result_offset,
				TypeIndex{0, call_op.returnType()},
				call_op.referenced_value_size_in_bits,
				call_op.returns_reference,
				call_op.returns_rvalue_reference);
			FLASH_LOG_FORMAT(Codegen, Debug,
							 "Marked function call result at offset {} as reference return",
							 result_offset);
		}

			// No stack cleanup needed after call:
			// - Windows x64 ABI: Uses pre-allocated shadow space, not PUSH
			// - Linux System V AMD64: Arguments in registers or pushed before call, stack pointer already adjusted

		return;
	}

		// All function calls should use typed payload (CallOp)
		// Legacy operand-based path has been removed for better maintainability
	throw InternalError("Function call without typed payload - should not happen");
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::emitSameTypeCopyOrMoveConstructorCall(TypeIndex type_index, int object_offset, bool object_is_pointer, const TypedValue& source_arg, bool prefer_move) {
	const TypeInfo* type_info_ptr = tryGetTypeInfo(type_index);
	if (!type_info_ptr) {
		return false;
	}
	const TypeInfo& type_info = *type_info_ptr;
	const StructTypeInfo* struct_info = type_info.getStructInfo();
	if (!struct_info) {
		return false;
	}

	const StructMemberFunction* selected_ctor = struct_info->findPreferredSameTypeConstructor(prefer_move);

	if (!selected_ctor) {
		return false;
	}

	const auto& ctor_node = selected_ctor->function_decl.as<ConstructorDeclarationNode>();
	if (ctor_node.parameter_nodes().empty() || !ctor_node.parameter_nodes()[0].is<DeclarationNode>()) {
		return false;
	}

		// If the constructor has more than 1 parameter (e.g. Foo(const Foo&, int=0)),
		// fall through to the handleConstructorCall path which supports
		// fillInConstructorDefaultArguments for multi-param ctors.
	if (ctor_node.parameter_nodes().size() > 1) {
		return false;
	}

	flushAllDirtyRegisters();

	X64Register this_reg = getIntParamReg<TWriterClass>(0);
	if (object_is_pointer) {
		emitMovFromFrame(this_reg, object_offset);
	} else {
		emitLeaFromFrame(this_reg, object_offset);
	}

	const bool has_most_derived_flag = std::is_same_v<TWriterClass, ObjectFileWriter> && NameMangling::usesMsvcMostDerivedConstructorFlag(struct_info);
	const bool flag_before_argument = has_most_derived_flag && ctor_node.is_variadic();
	X64Register source_reg = getIntParamReg<TWriterClass>(flag_before_argument ? 2 : 1);
	if (std::holds_alternative<TempVar>(source_arg.value)) {
		TempVar source_temp = std::get<TempVar>(source_arg.value);
			// Backend lowering must not rely on GlobalTempVarMetadataStorage here because that
			// metadata is populated during IR generation and later reused across multiple
			// functions. Use only current-function stack-side indirect-storage info.
		int32_t source_offset = getStackOffsetFromTempVar(source_temp, source_arg.size_in_bits.value);
		auto source_ref_info = getIndirectStackInfo(source_offset);
		if (!source_ref_info.has_value() && source_arg.size_in_bits != SizeInBits{64}) {
			int32_t pointer_source_offset = getStackOffsetFromTempVar(source_temp, 64);
			if (pointer_source_offset != source_offset) {
				auto pointer_ref_info = getIndirectStackInfo(pointer_source_offset);
				if (pointer_ref_info.has_value()) {
					source_offset = pointer_source_offset;
					source_ref_info = pointer_ref_info;
				}
			}
		}

		if (source_ref_info.has_value()) {
			emitMovFromFrame(source_reg, source_offset);
		} else {
			emitLeaFromFrame(source_reg, source_offset);
		}
	} else if (std::holds_alternative<StringHandle>(source_arg.value) || std::holds_alternative<LocalVarId>(source_arg.value)) {
		if (!emitLoadAddressLikeArgument(source_reg, source_arg)) {
			throw InternalError("Same-type constructor source variable is not addressable");
		}
	} else {
		return false;
	}

	if constexpr (std::is_same_v<TWriterClass, ObjectFileWriter>) {
		if (has_most_derived_flag) {
			emitMovImm32(getIntParamReg<TWriterClass>(flag_before_argument ? 1 : 2), 1);
		}
		const auto mangled_name = NameMangling::generateMangledNameForConstructor(type_info, &ctor_node, NameMangling::ConstructorVariant::Complete);
		emitCall(std::string(mangled_name.view()));
	} else {
		std::vector<TypeSpecifierNode> parameter_types;
		parameter_types.push_back(ctor_node.parameter_nodes()[0].as<DeclarationNode>().type_specifier_node());

		std::string struct_name = std::string(StringTable::getStringView(type_info.name()));
		std::string function_name;
		std::string class_name;
		size_t last_colon_pos = struct_name.rfind("::");
		if (last_colon_pos != std::string::npos) {
			function_name = struct_name.substr(last_colon_pos + 2);
			class_name = struct_name;
		} else {
			function_name = struct_name;
			class_name = struct_name;
		}

		TypeSpecifierNode void_return(TypeIndex{}.withCategory(TypeCategory::Void), 0, Token{}, CVQualifier::None, ReferenceQualifier::None);
		ObjectFileWriter::FunctionSignature sig(void_return, parameter_types);
		sig.class_name = class_name;

		emitCall(std::string(writer.generateMangledName(function_name, sig)));
	}

	regAlloc.invalidateCallerSavedRegisters();
	regAlloc.reset();
	return true;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleConstructorCall(const IrInstruction& instruction) {
		// Constructor call format: ConstructorCallOp {target_type_index, object, arguments}
	const ConstructorCallOp& ctor_op = instruction.getTypedPayload<ConstructorCallOp>();

	flushAllDirtyRegisters();

		// Get the object's stack offset
	int object_offset = 0;
	bool object_is_pointer = false;	// Declare early so RVO branch can set it

	const ConstructorDeclarationNode* actual_ctor = ctor_op.resolved_constructor;
	const TypeInfo* const actual_ctor_owner_type_info = constructorTargetTypeInfo(ctor_op);
	if (!actual_ctor_owner_type_info) {
		throw InternalError("ConstructorCallOp missing target type info");
	}
	const std::string_view resolved_struct_name = StringTable::getStringView(actual_ctor_owner_type_info->name());

	if (std::holds_alternative<TempVar>(ctor_op.object)) {
		const TempVar temp_var = std::get<TempVar>(ctor_op.object);

			// Get struct size for proper stack allocation
		int struct_size_bits = actual_ctor_owner_type_info->sizeInBits().value;
		FLASH_LOG_FORMAT(Codegen, Debug,
						 "Constructor for {} used resolved ctor type_info with size {} bits",
						 resolved_struct_name, struct_size_bits);

			// TempVars can be either stack-allocated or heap-allocated
			// Use is_heap_allocated flag to distinguish:
			// - Heap-allocated (from new): TempVar holds a pointer, use MOV to load it
			// - Stack-allocated (RVO/NRVO): TempVar is the object location, use LEA to get address
		object_offset = getStackOffsetFromTempVar(temp_var, struct_size_bits);
		object_is_pointer = ctor_op.is_heap_allocated;
	} else if (std::holds_alternative<LocalVarId>(ctor_op.object)) {
		const LocalVarId object_id = std::get<LocalVarId>(ctor_op.object);
		object_offset = getVariableOffsetOrThrow(object_id, "Constructor call local object");
		object_is_pointer = isPointerBaseStorage(object_offset) || ctor_op.is_heap_allocated;

			// If this is an array element constructor call, adjust offset for the specific element
		if (ctor_op.array_index.has_value()) {
			size_t element_size = toSizeT(actual_ctor_owner_type_info->sizeInBytes());
			size_t index = ctor_op.array_index.value();
			object_offset += static_cast<int>(index * element_size);
		}
	} else {
		StringHandle var_name_handle = std::get<StringHandle>(ctor_op.object);
		auto it = variable_scopes.back().variables.find(var_name_handle);
		if (it == variable_scopes.back().variables.end()) {
			throw InternalError("Constructor call: variable not found in variables map: " + std::string(StringTable::getStringView(var_name_handle)));
		}
		object_offset = it->second.offset;
		object_is_pointer = (StringTable::getStringView(var_name_handle) == "this");

			// If this is an array element constructor call, adjust offset for the specific element
		if (ctor_op.array_index.has_value()) {
				// Look up struct size to calculate element offset
			size_t element_size = toSizeT(actual_ctor_owner_type_info->sizeInBytes());
			size_t index = ctor_op.array_index.value();
				// Adjust offset: base_offset + (index * element_size)
			object_offset += static_cast<int>(index * element_size);
		}
	}

	if (ctor_op.use_return_slot) {
		if (ctor_op.return_slot_offset.has_value()) {
			object_offset = ctor_op.return_slot_offset.value();
			object_is_pointer = false;
		} else {
			auto return_slot_it = variable_scopes.back().variables.find(StringTable::getOrInternStringHandle("__return_slot"));
			if (return_slot_it == variable_scopes.back().variables.end()) {
				throw InternalError("Constructor marked for return-slot construction has no hidden return slot");
			}
			object_offset = return_slot_it->second.offset;
			object_is_pointer = true;
		}
	}

	X64Register this_reg = getIntParamReg<TWriterClass>(0);

	FLASH_LOG_FORMAT(Codegen, Debug,
					 "Constructor call for {}: object_is_pointer={}, object_offset={}, base_class_offset={}",
					 resolved_struct_name, object_is_pointer, object_offset, ctor_op.base_class_offset);

	auto loadThisArgument = [&]() {
		if (object_is_pointer) {
			emitMovFromFrame(this_reg, object_offset);
			if (ctor_op.base_class_offset != 0) {
				emitAddRegImm32(textSectionData, this_reg, ctor_op.base_class_offset);
			}
		} else {
			emitLeaFromFrame(this_reg, object_offset + ctor_op.base_class_offset);
		}
	};

	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
		loadThisArgument();
	}

		// Process constructor parameters (if any) - similar to function call
	const size_t num_params = ctor_op.arguments.size();
	const bool has_most_derived_flag = std::is_same_v<TWriterClass, ObjectFileWriter> &&
		NameMangling::usesMsvcMostDerivedConstructorFlag(actual_ctor_owner_type_info->getStructInfo());
	const bool flag_before_arguments = has_most_derived_flag && actual_ctor != nullptr && actual_ctor->is_variadic();
	const size_t win64_argument_start = flag_before_arguments ? 2 : 1;
	const auto win64_copies = emitWin64SmallIndirectArgumentCopies(ctor_op.arguments, 1 + has_most_derived_flag);

		// Phase 4 helper: builds a TypeSpecifierNode from TypedValue metadata.
		// Centralises the .type dependency so it can later be replaced with IrType-based logic.
	auto buildTypeSpecFromTypedValue = [](const TypedValue& arg) {
		const SizeInBits arg_size_bits = arg.size_in_bits;
		TypeSpecifierNode ts = isIrStructType(arg.effectiveIrType())
								   ? TypeSpecifierNode(arg.type_index.withCategory(arg.typeEnum()), arg_size_bits, Token{}, CVQualifier::None, ReferenceQualifier::None)
								   : TypeSpecifierNode(arg.typeEnum(), TypeQualifier::None, arg_size_bits, Token{}, CVQualifier::None);
		if (arg.pointer_depth.is_pointer()) {
			for (int i = 0; i < arg.pointer_depth.value; ++i) {
				ts.add_pointer_level();
			}
		}
		ts.set_reference_qualifier(arg.ref_qualifier);
		ts.set_cv_qualifier(arg.cv_qualifier);
		return ts;
	};

	if (!actual_ctor && num_params != 0) {
		throw InternalError(std::string(StringBuilder()
											.append("ConstructorCallOp reached IRConverter without resolved constructor for '")
											.append(resolved_struct_name)
											.append("'")
											.commit()));
	}

		// Extract parameter types for constructor argument lowering.
	std::vector<TypeSpecifierNode> parameter_types;
	if (actual_ctor) {
		const auto& ctor_params = actual_ctor->parameter_nodes();
		for (size_t i = 0; i < num_params && i < ctor_params.size(); ++i) {
			if (ctor_params[i].is<DeclarationNode>()) {
				const auto& param_decl = ctor_params[i].as<DeclarationNode>();
				{
					auto param_type_spec = param_decl.type_specifier_node();
					parameter_types.push_back(param_type_spec);
					continue;
				}
			}
				// Recovery within the resolved-constructor path: if the parameter
				// declaration does not carry a TypeSpecifierNode, reconstruct the type
				// from the already-lowered TypedValue metadata.
			const TypedValue& arg = ctor_op.arguments[i];
			parameter_types.push_back(buildTypeSpecFromTypedValue(arg));
		}
	}

		// Process constructor parameters: first handle stack overflow args, then register args
	const size_t max_int_regs = getMaxIntParamRegs<TWriterClass>();
	const size_t max_float_regs = getMaxFloatParamRegs<TWriterClass>();
	size_t shadow_space = getShadowSpaceSize<TWriterClass>();

		// First pass: identify and place stack arguments.
	{
		size_t temp_int_idx = 1;	 // Start at 1 because 'this' uses register 0
		size_t temp_float_idx = 0;
		size_t stack_arg_count = 0;

		for (size_t i = 0; i < num_params; ++i) {
			const TypedValue& arg = ctor_op.arguments[i];
			const TypeSpecifierNode* param_type_spec = (i < parameter_types.size()) ? &parameter_types[i] : nullptr;
			const bool is_reference_param = param_type_spec
												? (param_type_spec->is_reference() || param_type_spec->is_rvalue_reference())
												: arg.is_reference();
			const bool is_float_arg = param_type_spec
										  ? (isIrFloatingPointType(toIrType(param_type_spec->type())) && param_type_spec->pointer_depth() == 0 && !is_reference_param)
										  : (isIrFloatingPointType(arg.effectiveIrType()) && !arg.pointer_depth.is_pointer() && !arg.is_reference());
			const std::optional<SysVAbiValueLayout> sysv_aggregate =
				is_reference_param ? std::nullopt : classifySysVAggregate(arg);
			const int source_base_adjustment = (i == 0) ? ctor_op.source_base_class_offset : 0;

			bool goes_on_stack = false;
			if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
				const size_t position = i + win64_argument_start;
				goes_on_stack = position >= WIN64_INT_PARAM_REGS.size();
			} else if (sysv_aggregate.has_value()) {
				if (sysv_aggregate->isMemory() ||
					temp_int_idx + sysv_aggregate->integerRegisterCount() > max_int_regs ||
					temp_float_idx + sysv_aggregate->sseRegisterCount() > max_float_regs) {
					goes_on_stack = true;
				} else {
					temp_int_idx += sysv_aggregate->integerRegisterCount();
					temp_float_idx += sysv_aggregate->sseRegisterCount();
				}
			} else if (is_float_arg) {
				if (temp_float_idx >= max_float_regs) {
					goes_on_stack = true;
				}
				temp_float_idx++;
			} else {
				if (temp_int_idx + 1 > max_int_regs) {
					goes_on_stack = true;
				}
				temp_int_idx++;
			}

			if (goes_on_stack) {
				const int stack_offset = std::is_same_v<TWriterClass, ElfFileWriter>
											 ? static_cast<int>(shadow_space + stack_arg_count * 8)
												 : static_cast<int>(getWin64CallerOverflowOffset(i + win64_argument_start));

				if (emitWin64ArgumentCopyToStack(win64_copies, i, stack_offset)) {
					++stack_arg_count;
					continue;
				}
				if (is_float_arg) {
					X64Register temp_xmm = allocateXMMRegisterWithSpilling();
					if (std::holds_alternative<double>(arg.value)) {
						double float_value = std::get<double>(arg.value);
						uint64_t bits;
						if (arg.effectiveIrType() == IrType::Float) {
							float float_val = static_cast<float>(float_value);
							uint32_t float_bits;
							std::memcpy(&float_bits, &float_val, sizeof(float_bits));
							bits = float_bits;
						} else {
							std::memcpy(&bits, &float_value, sizeof(bits));
						}
						X64Register temp_gpr = allocateRegisterWithSpilling();
						emitMovImm64(temp_gpr, bits);
						emitMovqGprToXmm(temp_gpr, temp_xmm);
						regAlloc.release(temp_gpr);
					} else if (const auto* temp_var = std::get_if<TempVar>(&arg.value)) {
						int var_offset = getStackOffsetFromTempVar(*temp_var);
						emitFloatMovFromFrame(temp_xmm, var_offset, arg.effectiveIrType() == IrType::Float);
					} else if (const std::optional<VariableKey> arg_key = variableKeyOf(arg.value); arg_key.has_value()) {
						int var_offset = getVariableOffsetOrThrow(*arg_key, "handleConstructorCall stack float arg");
						emitFloatMovFromFrame(temp_xmm, var_offset, arg.effectiveIrType() == IrType::Float);
					}
					emitFloatStoreToRSP(textSectionData, temp_xmm, stack_offset, arg.effectiveIrType() == IrType::Float);
					regAlloc.release(temp_xmm);
					stack_arg_count++;
				} else if (is_reference_param || shouldPassStructByAddress(arg)) {
						// Match handleFunctionCall: references and ABI-required by-address
						// struct arguments must spill their address, not their value.
					X64Register temp_reg = allocateRegisterWithSpilling();
					if (!emitLoadAddressLikeArgument(temp_reg, arg, source_base_adjustment)) {
						throw InternalError("Stack constructor argument marked pass-by-address is not addressable");
					}
					emitStoreToRSP(textSectionData, temp_reg, stack_offset);
					regAlloc.release(temp_reg);
					stack_arg_count++;
				} else if (sysv_aggregate.has_value()) {
					emitAggregateToStack(arg, stack_offset);
					stack_arg_count += static_cast<size_t>((arg.size_in_bits.value + 63) / 64);
				} else {
					X64Register temp_reg = loadTypedValueIntoRegister(arg);
					emitStoreToRSP(textSectionData, temp_reg, stack_offset);
					regAlloc.release(temp_reg);
					stack_arg_count++;
				}
			}
		}
	}

		// Second pass: load register arguments.
	size_t int_reg_index = 1;  // Start at 1 because index 0 (RDI/RCX) is 'this' pointer
	size_t float_reg_index = 0;

	for (size_t i = 0; i < num_params; ++i) {
		const TypedValue& arg = ctor_op.arguments[i];
		const TypeSpecifierNode* param_type_spec = (i < parameter_types.size()) ? &parameter_types[i] : nullptr;
		TypeCategory paramType = param_type_spec ? param_type_spec->type() : arg.typeEnum();
		int paramSize = param_type_spec ? getTypeSpecSizeBits(*param_type_spec) : arg.size_in_bits.value;
		const IrValue& paramValue = arg.value;
		bool arg_is_reference = param_type_spec
									? (param_type_spec->is_reference() || param_type_spec->is_rvalue_reference())
									: arg.is_reference();
		const int source_base_adjustment = (i == 0) ? ctor_op.source_base_class_offset : 0;

		bool is_float_arg =
			(paramType == TypeCategory::Float || paramType == TypeCategory::Double) &&
			(param_type_spec ? param_type_spec->pointer_depth() == 0 : !arg.pointer_depth.is_pointer()) &&
			!arg_is_reference;
		bool is_reference_param = arg_is_reference;
		const std::optional<SysVAbiValueLayout> sysv_aggregate =
			is_reference_param ? std::nullopt : classifySysVAggregate(arg);

		if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
			const size_t position = i + win64_argument_start;
			if (position >= WIN64_INT_PARAM_REGS.size()) {
				continue;
			}

			const Win64ScalarArgumentClass argument_class =
				is_float_arg ? Win64ScalarArgumentClass::FloatingPoint
							 : Win64ScalarArgumentClass::Integer;
			const X64Register target_reg =
				getWin64ScalarArgumentRegister(position, argument_class);

			if (is_float_arg) {
				if (std::holds_alternative<double>(paramValue)) {
					double float_value = std::get<double>(paramValue);
					uint64_t bits;
					if (paramType == TypeCategory::Float) {
						float float_val = static_cast<float>(float_value);
						uint32_t float_bits;
						std::memcpy(&float_bits, &float_val, sizeof(float_bits));
						bits = float_bits;
					} else {
						std::memcpy(&bits, &float_value, sizeof(bits));
					}
					X64Register temp_gpr = allocateRegisterWithSpilling();
					emitMovImm64(temp_gpr, bits);
					emitMovqGprToXmm(temp_gpr, target_reg);
					regAlloc.release(temp_gpr);
				} else if (const auto* temp_var_ptr = std::get_if<TempVar>(&paramValue)) {
					int param_offset = getStackOffsetFromTempVar(*temp_var_ptr);
					emitFloatMovFromFrame(target_reg, param_offset, paramType == TypeCategory::Float);
				} else if (const std::optional<VariableKey> key_ptr = variableKeyOf(paramValue); key_ptr.has_value()) {
					if (findVariableInfo(*key_ptr) == nullptr && emitGlobalScalarLoad(target_reg, arg)) {
						continue;
					}
					int param_offset = getVariableOffsetOrThrow(
						*key_ptr,
						"handleConstructorCall register float arg");
					emitFloatMovFromFrame(target_reg, param_offset, paramType == TypeCategory::Float);
				}
				if (actual_ctor != nullptr && actual_ctor->is_variadic()) {
					emitMovqXmmToGpr(target_reg, getIntParamReg<TWriterClass>(position));
				}
				continue;
			}

			if (emitWin64ArgumentCopyAddress(target_reg, win64_copies, i)) {
				continue;
			}
			const bool should_pass_address = is_reference_param || shouldPassStructByAddress(arg);
			if (should_pass_address &&
				(std::holds_alternative<StringHandle>(paramValue) ||
				 std::holds_alternative<LocalVarId>(paramValue) ||
				 std::holds_alternative<TempVar>(paramValue))) {
				if (!emitLoadAddressLikeArgument(target_reg, arg, source_base_adjustment)) {
					throw InternalError("Register constructor argument marked pass-by-address is not addressable");
				}
				continue;
			}

			if (std::holds_alternative<unsigned long long>(paramValue)) {
				unsigned long long value = std::get<unsigned long long>(paramValue);
				if (paramSize == 32) {
					emitMovImm32(target_reg, static_cast<uint32_t>(value));
				} else {
					emitMovImm64(target_reg, value);
				}
			} else if (const auto* temp_var_ptr = std::get_if<TempVar>(&paramValue)) {
				int param_offset = getStackOffsetFromTempVar(*temp_var_ptr);
				emitMovFromFrameSized(
					SizedRegister{target_reg, 64, false},
					SizedStackSlot{param_offset, paramSize, isSignedType(paramType)});
			} else if (const std::optional<VariableKey> key_ptr = variableKeyOf(paramValue); key_ptr.has_value()) {
				if (findVariableInfo(*key_ptr) == nullptr && emitGlobalScalarLoad(target_reg, arg)) {
					continue;
				}
				int param_offset = getVariableOffsetOrThrow(
					*key_ptr,
					"handleConstructorCall register integer arg");
				emitMovFromFrameSized(
					SizedRegister{target_reg, 64, false},
					SizedStackSlot{param_offset, paramSize, isSignedType(paramType)});
			}
			continue;
		}

		if (sysv_aggregate.has_value()) {
			const bool fits_registers = !sysv_aggregate->isMemory() &&
				int_reg_index + sysv_aggregate->integerRegisterCount() <= max_int_regs &&
				float_reg_index + sysv_aggregate->sseRegisterCount() <= max_float_regs;
			if (fits_registers) {
				emitSysVAggregateToRegisters(arg, *sysv_aggregate, int_reg_index, float_reg_index);
			}
			continue;
		}

			// Determine which register to use based on parameter type
		if (is_float_arg && float_reg_index < max_float_regs) {
				// Use XMM register for floating-point parameters
			X64Register target_xmm = getFloatParamReg<TWriterClass>(float_reg_index++);

				// Handle floating-point immediate values (double literals)
			if (std::holds_alternative<double>(paramValue)) {
				double float_value = std::get<double>(paramValue);

					// Convert to appropriate bit pattern (float or double)
				uint64_t bits;
				if (paramType == TypeCategory::Float) {
					float float_val = static_cast<float>(float_value);
					uint32_t float_bits;
					std::memcpy(&float_bits, &float_val, sizeof(float_bits));
					bits = float_bits; // Zero-extend to 64-bit
				} else {
					std::memcpy(&bits, &float_value, sizeof(bits));
				}

					// Load bit pattern into temp GPR first
				X64Register temp_gpr = allocateRegisterWithSpilling();
				emitMovImm64(temp_gpr, bits);

					// Move from GPR to XMM register using movq
				emitMovqGprToXmm(temp_gpr, target_xmm);

				regAlloc.release(temp_gpr);
			} else if (const auto* temp_var_ptr = std::get_if<TempVar>(&paramValue)) {
					// Load from temp variable
				const TempVar temp_var = *temp_var_ptr;
				int param_offset = getStackOffsetFromTempVar(temp_var);
				bool is_float = (paramType == TypeCategory::Float);
				emitFloatMovFromFrame(target_xmm, param_offset, is_float);
			} else if (const std::optional<VariableKey> key_ptr = variableKeyOf(paramValue); key_ptr.has_value()) {
				const VariableInfo* info = findVariableInfo(*key_ptr);
				if (info != nullptr) {
					int param_offset = info->offset;
					bool is_float = (paramType == TypeCategory::Float);
					emitFloatMovFromFrame(target_xmm, param_offset, is_float);
				}
			}
		} else if (!is_float_arg) {
			if (int_reg_index + 1 <= max_int_regs) {
					// Use integer register(s) for non-floating-point parameters
				X64Register target_reg = getIntParamReg<TWriterClass>(int_reg_index++);
				bool should_pass_address = is_reference_param || shouldPassStructByAddress(arg);

				if (should_pass_address && (std::holds_alternative<StringHandle>(paramValue) || std::holds_alternative<LocalVarId>(paramValue) || std::holds_alternative<TempVar>(paramValue))) {
					if (!emitLoadAddressLikeArgument(target_reg, arg, source_base_adjustment)) {
						throw InternalError("Register constructor argument marked pass-by-address is not addressable");
					}
					continue;
				}

				if (std::holds_alternative<unsigned long long>(paramValue)) {
						// Immediate value
					unsigned long long value = std::get<unsigned long long>(paramValue);

						// For 32-bit parameters, use 32-bit MOV to properly handle signed values
						// For negative values stored as 64-bit unsigned, truncate to 32-bit
					if (paramSize == 32) {
						uint32_t value32 = static_cast<uint32_t>(value);
						emitMovImm32(target_reg, value32);
					} else {
							// For 64-bit parameters or other sizes, use 64-bit MOV
						emitMovImm64(target_reg, value);
					}
				} else if (std::holds_alternative<TempVar>(paramValue)) {
						// Load from temp variable
					const TempVar temp_var = std::get<TempVar>(paramValue);
					int param_offset = getStackOffsetFromTempVar(temp_var);
					emitMovFromFrameSized(
						SizedRegister{target_reg, 64, false},
						SizedStackSlot{param_offset, paramSize, isSignedType(paramType)});
				} else if (const std::optional<VariableKey> key_ptr = variableKeyOf(paramValue); key_ptr.has_value()) {
						// Load from variable
					const VariableInfo* info = findVariableInfo(*key_ptr);
					if (info != nullptr) {
						int param_offset = info->offset;
						emitMovFromFrameSized(
							SizedRegister{target_reg, 64, false},
							SizedStackSlot{param_offset, paramSize, isSignedType(paramType)});
					}
				}
			} else {
				int_reg_index++;
			}
		}
			// Args that don't fit in registers were already placed on the stack in the first pass above
	}

	if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
		if (has_most_derived_flag) {
			const size_t position = flag_before_arguments ? 1 : num_params + 1;
			const bool on_stack = position >= WIN64_INT_PARAM_REGS.size();
			const X64Register flag_reg = on_stack ? X64Register::R11 : getIntParamReg<TWriterClass>(position);
			if (ctor_op.forwards_msvc_most_derived) {
				const auto flag = StringTable::getOrInternStringHandle(kMsvcMostDerivedConstructorParameter);
				emitMovFromFrameBySize(flag_reg, getVariableOffsetOrThrow(flag, "Delegating constructor ABI flag"), 32);
			} else {
				emitMovImm32(flag_reg, ctor_op.call_base_object_variant ? 0 : 1);
			}
			if (on_stack) {
				emitStoreToRSP(textSectionData, flag_reg, static_cast<int>(getWin64CallerOverflowOffset(position)));
			}
		}
		loadThisArgument();
	}

	std::array<uint8_t, 5> callInst = {0xE8, 0, 0, 0, 0};
	textSectionData.insert(textSectionData.end(), callInst.begin(), callInst.end());

	if constexpr (std::is_same_v<TWriterClass, ObjectFileWriter>) {
		const auto variant = ctor_op.call_base_object_variant ? NameMangling::ConstructorVariant::BaseObject : NameMangling::ConstructorVariant::Complete;
		const auto mangled_name = NameMangling::generateMangledNameForConstructor(*actual_ctor_owner_type_info, actual_ctor, variant);
		writer.add_relocation(textSectionData.size() - 4, mangled_name.view());
	} else {
		const size_t last_colon_pos = resolved_struct_name.rfind("::");
		const auto function_name = last_colon_pos == std::string_view::npos ? resolved_struct_name : resolved_struct_name.substr(last_colon_pos + 2);
		TypeSpecifierNode void_return(TypeCategory::Void, TypeQualifier::None, 0, Token{}, CVQualifier::None);
		ObjectFileWriter::FunctionSignature sig(void_return, parameter_types);
		sig.class_name = std::string(resolved_struct_name);
		sig.use_base_object_ctor_variant = ctor_op.call_base_object_variant;
		writer.add_relocation(textSectionData.size() - 4, writer.generateMangledName(function_name, sig));
	}

		// Invalidate caller-saved registers (function calls clobber them)
	regAlloc.invalidateCallerSavedRegisters();

	regAlloc.reset();
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleDestructorCall(const IrInstruction& instruction) {
		// Destructor call format: DestructorCallOp {struct_name, object}
	const DestructorCallOp& dtor_op = instruction.getTypedPayload<DestructorCallOp>();

	flushAllDirtyRegisters();

	std::string_view struct_name = StringTable::getStringView(dtor_op.struct_name);

		// Get the object's stack offset
	int object_offset = 0;
	if (const auto* temp_var_ptr = std::get_if<TempVar>(&dtor_op.object)) {
		const TempVar temp_var = *temp_var_ptr;
		object_offset = getStackOffsetFromTempVar(temp_var);
	} else {
		const VariableKey object_key = variableKeyOf(dtor_op.object).value();
		const VariableInfo* var_info = findVariableInfo(object_key);
		if (!var_info) {
			throw InternalError("Destructor call: variable not found in variables map");
		}
		object_offset = var_info->offset;
	}

		// Check if the object is a pointer (needs to be loaded, not addressed)
		// This includes 'this' pointer, heap pointers, and any frontend-marked pointer temp.
	bool object_is_pointer = dtor_op.object_is_pointer;
	if (const auto* string_ptr = std::get_if<StringHandle>(&dtor_op.object)) {
		StringHandle obj_handle = *string_ptr;
		object_is_pointer = object_is_pointer || (StringTable::getStringView(obj_handle) == "this");
	} else if (std::holds_alternative<LocalVarId>(dtor_op.object)) {
		object_is_pointer = object_is_pointer || isPointerBaseStorage(object_offset);
	}

		// Load the address of the object into the first parameter register ('this' pointer)
		// Use platform-specific register: RDI on Linux, RCX on Windows
	X64Register this_reg = getIntParamReg<TWriterClass>(0);
	if (object_is_pointer) {
			// For pointers (this, heap-allocated): reload the pointer value (not its address)
			// MOV this_reg, [RBP + object_offset]
		emitMovFromFrame(this_reg, object_offset);
		if (dtor_op.base_class_offset != 0) {
			emitAddRegImm32(textSectionData, this_reg, dtor_op.base_class_offset);
		}
	} else {
			// For regular stack objects: get the address
			// LEA this_reg, [RBP + object_offset]
		emitLeaFromFrame(this_reg, object_offset + dtor_op.base_class_offset);
	}

	const auto variant = dtor_op.call_base_object_variant ? NameMangling::DestructorVariant::BaseObject : NameMangling::DestructorVariant::CompleteObject;
	emitCall(buildDestructorMangledNameFromString(struct_name, variant));

		// Invalidate caller-saved registers (function calls clobber them)
	regAlloc.invalidateCallerSavedRegisters();

	regAlloc.reset();

	if (const auto* local_id = std::get_if<LocalVarId>(&dtor_op.object)) {
		const auto flag_it = construction_flag_offsets_.find(local_id->value);
		if (flag_it != construction_flag_offsets_.end()) {
			emitMovDwordImmToFrame(flag_it->second, 0);
		}
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleVirtualCall(const IrInstruction& instruction) {
		// Extract VirtualCallOp typed payload
	const VirtualCallOp& op = instruction.getTypedPayload<VirtualCallOp>();

	flushAllDirtyRegisters();

		// A hidden aggregate return slot occupies argument position zero on both ABIs,
		// so 'this' shifts from position zero to position one when one is present.
	const bool uses_return_slot = op.usesReturnSlot();
	const size_t param_shift = uses_return_slot ? 1 : 0;

		// Get result offset
	assert(std::holds_alternative<TempVar>(op.result.value) && "VirtualCallOp result must be a TempVar");
	const TempVar& result_var = std::get<TempVar>(op.result.value);
	const bool returns_valueless_void =
		op.result.effectiveIrType() == IrType::Void &&
		!op.returns_reference &&
		!op.result.pointer_depth.is_pointer();
	int result_offset = 0;
	if (!returns_valueless_void) {
		if (op.result_to_hidden_return_slot) {
			// The callee constructs directly in our own hidden return slot.
		} else {
			result_offset = op.result_destination.has_value()
				? getVariableOffsetOrThrow(*op.result_destination, "virtual call result destination")
				: getStackOffsetFromTempVar(result_var);
		}
	}

		// Get object offset
	int object_offset = 0;
	bool object_is_global = false;
	StringHandle global_object_name{};
	if (const auto* temp_var_ptr = std::get_if<TempVar>(&op.object)) {
		const TempVar& temp_var = *temp_var_ptr;
		object_offset = getStackOffsetFromTempVar(temp_var);
	} else if (const auto* global_name = std::get_if<StringHandle>(&op.object);
			   global_name != nullptr && findVariableInfo(*global_name) == nullptr) {
		// Namespace-scope objects live at a global symbol instead of a frame slot.
		object_is_global = true;
		global_object_name = *global_name;
	} else {
		const VariableKey object_key = variableKeyOf(op.object).value();
		object_offset = getVariableOffsetOrThrow(object_key, "handleVirtualCall object");
	}

	const X64Register this_reg = getIntParamReg<TWriterClass>(param_shift);
	const auto win64_copies = emitWin64SmallIndirectArgumentCopies(op.arguments, 1 + param_shift);

	auto loadVirtualTarget = [&]() {
		if (object_is_global) {
			// The object is named by a global symbol, not a frame slot. A pointer
			// object loads the pointer value; a direct object uses its address.
			const uint32_t reloc_offset = op.is_pointer_access
				? emitMovRipRelative(this_reg, 64)
				: emitLeaRipRelative(this_reg);
			pending_global_relocations_.push_back({reloc_offset, global_object_name, IMAGE_REL_AMD64_REL32});
		} else if (op.is_pointer_access) {
			emitMovFromFrame(this_reg, object_offset);
		} else {
			emitLeaFromFrame(this_reg, object_offset);
		}

		emitMovRegFromMemRegSized(X64Register::RAX, this_reg, 64);
		const int vtable_offset = op.vtable_index * 8;
		if (vtable_offset == 0) {
			emitMovRegFromMemRegSized(X64Register::RAX, X64Register::RAX, 64);
		} else if (vtable_offset >= -128 && vtable_offset <= 127) {
			emitMovRegFromMemRegDisp8(
				X64Register::RAX,
				X64Register::RAX,
				static_cast<int8_t>(vtable_offset));
		} else {
			emitMovFromMemory(X64Register::RAX, X64Register::RAX, vtable_offset, 8);
		}
	};

		// Win64 and SysV both load explicit arguments before the call target: every
		// spill pass allocates temporaries that could otherwise clobber 'this' or RAX.
	if (!op.arguments.empty()) {
		size_t max_int_regs = getMaxIntParamRegs<TWriterClass>();
		size_t max_float_regs = getMaxFloatParamRegs<TWriterClass>();
		size_t shadow_space = getShadowSpaceSize<TWriterClass>();

		size_t int_reg_index = 1 + param_shift;
		size_t float_reg_index = 0;
		size_t stack_arg_count = 0;

		for (size_t i = 0; i < op.arguments.size(); ++i) {
			const auto& arg = op.arguments[i];
			const bool is_float_arg = isIrFloatingPointType(arg.effectiveIrType()) &&
				!arg.pointer_depth.is_pointer() && !arg.is_reference();

			bool use_register = false;
			if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
				use_register = i + 1 + param_shift < WIN64_INT_PARAM_REGS.size();
			} else {
				if (is_float_arg) {
					use_register = float_reg_index < max_float_regs;
					float_reg_index++;
				} else {
					use_register = int_reg_index < max_int_regs;
					int_reg_index++;
				}
			}

			if (!use_register) {
				const int stack_offset = std::is_same_v<TWriterClass, ElfFileWriter>
											 ? static_cast<int>(shadow_space + stack_arg_count * 8)
											 : static_cast<int>(getWin64CallerOverflowOffset(i + 1 + param_shift));
				if (emitWin64ArgumentCopyToStack(win64_copies, i, stack_offset)) {
					++stack_arg_count;
					continue;
				}
				if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
					if (is_float_arg) {
						X64Register temp_xmm = allocateXMMRegisterWithSpilling();
						if (const auto* literal = std::get_if<double>(&arg.value)) {
							uint64_t bits;
							if (arg.effectiveIrType() == IrType::Float) {
								const float float_value = static_cast<float>(*literal);
								uint32_t float_bits;
								std::memcpy(&float_bits, &float_value, sizeof(float_bits));
								bits = float_bits;
							} else {
								std::memcpy(&bits, literal, sizeof(bits));
							}
							X64Register temp_gpr = allocateRegisterWithSpilling();
							emitMovImm64(temp_gpr, bits);
							emitMovqGprToXmm(temp_gpr, temp_xmm);
							regAlloc.release(temp_gpr);
						} else if (const auto* temp_var = std::get_if<TempVar>(&arg.value)) {
							const int var_offset = getStackOffsetFromTempVar(*temp_var);
							emitFloatMovFromFrame(
								temp_xmm,
								var_offset,
								arg.effectiveIrType() == IrType::Float);
						} else if (const std::optional<VariableKey> arg_key = variableKeyOf(arg.value); arg_key.has_value()) {
							const int var_offset =
								getVariableOffsetOrThrow(*arg_key, "handleVirtualCall stack float arg");
							emitFloatMovFromFrame(
								temp_xmm,
								var_offset,
								arg.effectiveIrType() == IrType::Float);
						}
						emitFloatStoreToRSP(
							textSectionData,
							temp_xmm,
							stack_offset,
							arg.effectiveIrType() == IrType::Float);
						regAlloc.release(temp_xmm);
					} else if (arg.is_reference() || arg.storage == ValueStorage::ContainsAddress || shouldPassStructByAddress(arg)) {
						X64Register temp_reg = allocateRegisterWithSpilling();
						if (!emitLoadAddressLikeArgument(temp_reg, arg)) {
							throw InternalError("Stack virtual-call argument marked pass-by-address is not addressable");
						}
						emitStoreToRSP(textSectionData, temp_reg, stack_offset);
						regAlloc.release(temp_reg);
					} else {
						X64Register temp_reg = loadTypedValueIntoRegister(arg);
						emitStoreToRSP(textSectionData, temp_reg, stack_offset);
						regAlloc.release(temp_reg);
					}
				} else if (arg.is_reference() || arg.storage == ValueStorage::ContainsAddress) {
					X64Register temp_reg = allocateRegisterWithSpilling();
					if (!emitLoadAddressLikeArgument(temp_reg, arg)) {
						throw InternalError("Stack virtual-call argument marked pass-by-address is not addressable");
					}
					emitStoreToRSP(textSectionData, temp_reg, stack_offset);
					regAlloc.release(temp_reg);
				} else {
					X64Register temp_reg = loadTypedValueIntoRegister(arg);
					emitStoreToRSP(textSectionData, temp_reg, stack_offset);
					regAlloc.release(temp_reg);
				}
				stack_arg_count++;
			}
		}

		int_reg_index = 1 + param_shift;  // Reset; slot 0 is the hidden return slot, then 'this'
		float_reg_index = 0;

		for (size_t i = 0; i < op.arguments.size(); ++i) {
			const auto& arg = op.arguments[i];
			const bool is_float_arg = isIrFloatingPointType(arg.effectiveIrType()) &&
				!arg.pointer_depth.is_pointer() && !arg.is_reference();

			bool use_register = false;
			X64Register target_reg = X64Register::Count;
			if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
				const size_t position = i + 1 + param_shift;
				use_register = position < WIN64_INT_PARAM_REGS.size();
				if (use_register) {
					const Win64ScalarArgumentClass argument_class =
						is_float_arg ? Win64ScalarArgumentClass::FloatingPoint
									 : Win64ScalarArgumentClass::Integer;
					target_reg = getWin64ScalarArgumentRegister(position, argument_class);
				}
			} else {
				if (is_float_arg) {
					if (float_reg_index < max_float_regs) {
						use_register = true;
						target_reg = getFloatParamReg<TWriterClass>(float_reg_index);
					}
					float_reg_index++;
				} else {
					if (int_reg_index < max_int_regs) {
						use_register = true;
						target_reg = getIntParamReg<TWriterClass>(int_reg_index);
					}
					int_reg_index++;
				}
			}

			if (use_register) {
				if (emitWin64ArgumentCopyAddress(target_reg, win64_copies, i)) {
					continue;
				}
				if (is_float_arg) {
					if (std::holds_alternative<double>(arg.value)) {
						double float_value = std::get<double>(arg.value);
						uint64_t bits;
						if (arg.effectiveIrType() == IrType::Float) {
							float float_val = static_cast<float>(float_value);
							uint32_t float_bits;
							std::memcpy(&float_bits, &float_val, sizeof(float_bits));
							bits = float_bits;
						} else {
							std::memcpy(&bits, &float_value, sizeof(bits));
						}
						X64Register temp_gpr = allocateRegisterWithSpilling();
						emitMovImm64(temp_gpr, bits);
						emitMovqGprToXmm(temp_gpr, target_reg);
						regAlloc.release(temp_gpr);
					} else if (const auto* temp_var = std::get_if<TempVar>(&arg.value)) {
						int var_offset = getStackOffsetFromTempVar(*temp_var);
						bool is_float = (arg.effectiveIrType() == IrType::Float);
						emitFloatMovFromFrame(target_reg, var_offset, is_float);
					} else if (const std::optional<VariableKey> arg_key = variableKeyOf(arg.value); arg_key.has_value()) {
						if (findVariableInfo(*arg_key) == nullptr && emitGlobalScalarLoad(target_reg, arg)) {
							continue;
						}
						int var_offset = getVariableOffsetOrThrow(*arg_key, "loadTypedValueIntoRegister float");
						bool is_float = (arg.effectiveIrType() == IrType::Float);
						emitFloatMovFromFrame(target_reg, var_offset, is_float);
					}
				} else {
					if ((arg.is_reference() || arg.storage == ValueStorage::ContainsAddress || shouldPassStructByAddress(arg)) &&
						(std::holds_alternative<StringHandle>(arg.value) ||
						 std::holds_alternative<LocalVarId>(arg.value) ||
						 std::holds_alternative<TempVar>(arg.value))) {
						if (!emitLoadAddressLikeArgument(target_reg, arg)) {
							throw InternalError("Register virtual-call argument marked pass-by-address is not addressable");
						}
						continue;
					}
					if (const auto* ull_val = std::get_if<unsigned long long>(&arg.value)) {
						uint64_t imm_value = *ull_val;
						emitMovImm64(target_reg, imm_value);
					} else if (const auto* temp_var = std::get_if<TempVar>(&arg.value)) {
						int var_offset = getStackOffsetFromTempVar(*temp_var);
						emitMovFromFrame(target_reg, var_offset);
					} else if (const std::optional<VariableKey> arg_key = variableKeyOf(arg.value); arg_key.has_value()) {
						if (findVariableInfo(*arg_key) == nullptr && emitGlobalScalarLoad(target_reg, arg)) {
							continue;
						}
						int var_offset = getVariableOffsetOrThrow(*arg_key, "loadTypedValueIntoRegister integer");
						emitMovFromFrame(target_reg, var_offset);
					}
				}
			}
		}
	}

	loadVirtualTarget();

		// Load the hidden return slot after argument setup so temporary register traffic in
		// the spill/register passes cannot overwrite the ABI-mandated first parameter.
	if (uses_return_slot) {
		X64Register return_slot_reg = getIntParamReg<TWriterClass>(0);
		if (op.result_to_hidden_return_slot) {
			auto return_slot_it = variable_scopes.back().variables.find(StringTable::getOrInternStringHandle("__return_slot"));
			if (return_slot_it == variable_scopes.back().variables.end()) {
				throw InternalError("Virtual call forwarding into a hidden return slot has no hidden return slot");
			}
			emitMovFromFrame(return_slot_reg, return_slot_it->second.offset);
		} else {
			emitLeaFromFrame(return_slot_reg, result_offset);
		}

		FLASH_LOG_FORMAT(Codegen, Debug,
						 "Virtual call passes return slot address (offset {}) in register {}",
						 result_offset, static_cast<int>(return_slot_reg));
	}

	textSectionData.push_back(0xFF); // CALL r/m64
	textSectionData.push_back(0xD0); // ModR/M: RAX

		// Step 7: Store return value from RAX to result variable using the correct size.
		// A hidden-slot aggregate was constructed directly into the result location by
		// the callee, so RAX (the returned slot pointer) must not be stored over it.
	if (!returns_valueless_void && !uses_return_slot) {
		emitMovToFrameSized(
			SizedRegister{X64Register::RAX, 64, false},	// source: 64-bit register
			SizedStackSlot{result_offset, op.result.size_in_bits.value, isSignedType(op.result.typeEnum())}	// dest
		);
	}

	registerObjectReferenceCallResult(
		result_offset,
		TypeIndex{0, op.result.typeEnum()},
		op.referenced_value_size_in_bits,
		op.returns_reference,
		op.returns_rvalue_reference);

	regAlloc.reset();
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleHeapAlloc(const IrInstruction& instruction) {
	const HeapAllocOp& op = instruction.getTypedPayload<HeapAllocOp>();

	flushAllDirtyRegisters();

	constexpr X64Register alloc_param_reg = getIntParamReg<TWriterClass>(0);
	emitMovImm64(alloc_param_reg, static_cast<uint64_t>(op.size_in_bytes));
	emitCall(std::is_same_v<TWriterClass, ObjectFileWriter> ? "??2@YAPEAX_K@Z" : "malloc");

		// Invalidate caller-saved registers (function calls clobber them)
	regAlloc.invalidateCallerSavedRegisters();

		// Result is in RAX, store it to the result variable (pointer is always 64-bit)
	int result_offset = getStackOffsetFromTempVar(op.result);

	emitMovToFrameSized(
		SizedRegister{X64Register::RAX, 64, false},	// source: 64-bit register
		SizedStackSlot{result_offset, 64, false}	 // dest: 64-bit for pointer
	);

	regAlloc.reset();
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleHeapAllocArray(const IrInstruction& instruction) {
	const HeapAllocArrayOp& op = instruction.getTypedPayload<HeapAllocArrayOp>();

	flushAllDirtyRegisters();

		// Load count into RAX - handle TempVar, std::string_view (identifier), and constant values
		// Array counts are typically size_t (unsigned 64-bit on x64)
	if (std::holds_alternative<TempVar>(op.count)) {
			// Count is a TempVar - load from stack (assume 64-bit for size_t)
		TempVar count_var = std::get<TempVar>(op.count);
		int count_offset = getStackOffsetFromTempVar(count_var);
		emitMovFromFrameSized(
			SizedRegister{X64Register::RAX, 64, false},
			SizedStackSlot{count_offset, 64, false}	// size_t is 64-bit unsigned
		);
	} else if (std::holds_alternative<StringHandle>(op.count) || std::holds_alternative<LocalVarId>(op.count)) {
			// Count is an identifier - load from stack
		const VariableInfo* count_info = findVariableInfo(variableKeyOf(op.count).value());
		if (count_info == nullptr) {
			throw InternalError("Array size variable not found in scope");
			return;
		}
		int count_offset = count_info->offset;
		emitMovFromFrameSized(
			SizedRegister{X64Register::RAX, 64, false},
			SizedStackSlot{count_offset, 64, false}	// size_t is 64-bit unsigned
		);
	} else if (std::holds_alternative<unsigned long long>(op.count)) {
			// Count is a constant - load immediate value
		uint64_t count_value = std::get<unsigned long long>(op.count);

			// MOV RAX, immediate
		textSectionData.push_back(0x48); // REX.W prefix
		textSectionData.push_back(0xB8); // MOV RAX, imm64
		for (int i = 0; i < 8; ++i) {
			textSectionData.push_back(static_cast<uint8_t>((count_value >> (i * 8)) & 0xFF));
		}
	} else {
		throw InternalError("Count must be TempVar, std::string_view, or unsigned long long");
	}

		// Multiply count by element_size: IMUL RAX, element_size
	textSectionData.push_back(0x48); // REX.W prefix
	textSectionData.push_back(0x69); // IMUL r64, r/m64, imm32
	textSectionData.push_back(0xC0); // ModR/M: RAX, RAX
	for (int i = 0; i < 4; ++i) {
		textSectionData.push_back(static_cast<uint8_t>((op.size_in_bytes >> (i * 8)) & 0xFF));
	}

	if (op.needs_cookie) {
		emitAddImmToReg(textSectionData, X64Register::RAX, kArrayAllocationCookieSize);
	}

	constexpr X64Register alloc_param_reg = getIntParamReg<TWriterClass>(0);
	emitMovRegReg(alloc_param_reg, X64Register::RAX);
	emitCall(std::is_same_v<TWriterClass, ObjectFileWriter> ? "??_U@YAPEAX_K@Z" : "malloc");

		// Invalidate caller-saved registers (function calls clobber them)
	regAlloc.invalidateCallerSavedRegisters();

	if (op.needs_cookie) {
			// Store the element count at [RAX]: MOV [RAX], count
			// Re-load the count into RCX (2nd param reg) or another temp register
		X64Register count_reg = getIntParamReg<TWriterClass>(1);	 // RDX on Linux, RDX on Windows
			// Load count value into count_reg
		if (const auto* temp_var = std::get_if<TempVar>(&op.count)) {
			TempVar count_var = *temp_var;
			int count_offset = getStackOffsetFromTempVar(count_var);
			emitMovFromFrameSized(SizedRegister{count_reg, 64, false}, SizedStackSlot{count_offset, 64, false});
		} else if (std::holds_alternative<StringHandle>(op.count) || std::holds_alternative<LocalVarId>(op.count)) {
			const VariableInfo* count_info = findVariableInfo(variableKeyOf(op.count).value());
			if (count_info != nullptr) {
				emitMovFromFrameSized(SizedRegister{count_reg, 64, false}, SizedStackSlot{count_info->offset, 64, false});
			}
		} else if (const auto* ull_val = std::get_if<unsigned long long>(&op.count)) {
			emitMovImm64(count_reg, *ull_val);
		}
			// MOV QWORD PTR [RAX], count_reg
		emitStoreToMemory(textSectionData, count_reg, X64Register::RAX, 0, 8);
		emitAddImmToReg(textSectionData, X64Register::RAX, kArrayAllocationCookieSize);
	}

		// Result is in RAX (user pointer, past cookie if applicable)
	int result_offset = getStackOffsetFromTempVar(op.result);

	emitMovToFrameSized(
		SizedRegister{X64Register::RAX, 64, false},	// source: 64-bit register
		SizedStackSlot{result_offset, 64, false}	 // dest: 64-bit for pointer
	);

	regAlloc.reset();
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleHeapFree(const IrInstruction& instruction) {
	const HeapFreeOp& op = instruction.getTypedPayload<HeapFreeOp>();
	flushAllDirtyRegisters();

	constexpr X64Register pointer_reg = getIntParamReg<TWriterClass>(0);
	if (const auto* pointer = std::get_if<TempVar>(&op.pointer)) {
		emitMovFromFrame(pointer_reg, getStackOffsetFromTempVar(*pointer));
	} else if (const auto key = variableKeyOf(op.pointer)) {
		emitMovFromFrame(pointer_reg, getVariableOffsetOrThrow(*key, "Heap deallocation pointer"));
	} else {
		throw InternalError("Heap deallocation requires a materialized pointer");
	}

	if constexpr (std::is_same_v<TWriterClass, ObjectFileWriter>) {
		constexpr X64Register size_reg = getIntParamReg<TWriterClass>(1);
		bool sized = false;
		if (const auto* size_temp = std::get_if<TempVar>(&op.allocation_size)) {
			emitMovFromFrame(size_reg, getStackOffsetFromTempVar(*size_temp));
			sized = true;
		} else if (const auto size = std::get<unsigned long long>(op.allocation_size); size != 0) {
			emitMovImm64(size_reg, size);
			sized = true;
		}
		if (op.form == HeapAllocationForm::Array) {
			emitCall(sized ? "??_V@YAXPEAX_K@Z" : "??_V@YAXPEAX@Z");
		} else {
			emitCall(sized ? "??3@YAXPEAX_K@Z" : "??3@YAXPEAX@Z");
		}
	} else {
		emitCall("free");
	}
	regAlloc.reset();
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handlePlacementNew(const IrInstruction& instruction) {
	const PlacementNewOp& op = instruction.getTypedPayload<PlacementNewOp>();

	flushAllDirtyRegisters();

		// Load the placement address into RAX
		// The address can be a TempVar, identifier, or constant
	if (const auto* temp_var = std::get_if<TempVar>(&op.address)) {
			// Address is a TempVar - load from stack
		TempVar address_var = *temp_var;
		int address_offset = getStackOffsetFromTempVar(address_var);
		emitMovFromFrame(X64Register::RAX, address_offset);
	} else if (std::holds_alternative<StringHandle>(op.address) || std::holds_alternative<LocalVarId>(op.address)) {
			// Address is an identifier
		const VariableInfo* address_info = findVariableInfo(variableKeyOf(op.address).value());
		if (address_info == nullptr) {
			throw InternalError("Placement address variable not found in scope");
			return;
		}
		int address_offset = address_info->offset;
			// Arrays decay to pointers, so we compute their base address (LEA).
			// Regular pointer variables store an address value that needs to be loaded (MOV).
		if (address_info->is_array) {
			emitLeaFromFrame(X64Register::RAX, address_offset);
		} else {
			emitMovFromFrame(X64Register::RAX, address_offset);
		}
	} else if (const auto* ull_val = std::get_if<unsigned long long>(&op.address)) {
			// Address is a constant - load immediate value
		uint64_t address_value = *ull_val;
		emitMovImm64(X64Register::RAX, address_value);
	} else {
		throw InternalError("Placement address must be TempVar, identifier, or unsigned long long");
		return;
	}

		// Store the placement address to the result variable (pointer is always 64-bit)
		// No malloc call - we just use the provided address
	int result_offset = getStackOffsetFromTempVar(op.result);
	emitMovToFrameSized(
		SizedRegister{X64Register::RAX, 64, false},	// source: 64-bit register
		SizedStackSlot{result_offset, 64, false}	 // dest: 64-bit for pointer
	);

	regAlloc.reset();
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleTypeid(const IrInstruction& instruction) {
		// Typeid: returns pointer to type_info
	auto& op = instruction.getTypedPayload<TypeidOp>();

	flushAllDirtyRegisters();

	auto getTypeinfoSymbol = [&](TypeIndex type_index, StringHandle type_name_handle) -> std::string {
		if (op.canonical_type) {
			return writer.get_or_create_canonical_typeinfo(op.canonical_type);
		}
		if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			if (type_index.category() == TypeCategory::Struct) {
				if (type_index.is_valid()) {
					if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
						if (const StructTypeInfo* struct_info = type_info->getStructInfo()) {
							return writer.get_or_create_class_typeinfo(struct_info);
						}
					}
				}
				if (type_name_handle.isValid()) {
					return writer.get_or_create_class_typeinfo(StringTable::getStringView(type_name_handle));
				}
				return {};
			}
			return writer.get_or_create_builtin_typeinfo(type_index.category());
		} else {
			// Windows/COFF: use ??_R0 Type Descriptor symbols
			if (type_index.category() == TypeCategory::Struct) {
				if (type_name_handle.isValid()) {
					return writer.get_or_create_type_descriptor(StringTable::getStringView(type_name_handle), type_index);
				}
				return {};
			}
			// Built-in/arithmetic types: emit proper ??_R0<code>@8 descriptors
			// (e.g. ??_R0H@8 for int). This is required so that typeid(int)
			// produces a stable cross-TU pointer identity and so that the
			// runtime type_info::name() returns a usable mangled string.
			return writer.get_or_create_builtin_type_descriptor(type_index.category());
		}
	};

	if (op.is_type) {
			// typeid(Type) - compile-time constant
		StringHandle type_name_handle = std::get<StringHandle>(op.operand);
		std::string typeinfo_symbol = getTypeinfoSymbol(op.type_index, type_name_handle);
		if (typeinfo_symbol.empty()) {
			std::string_view type_name_sv = type_name_handle.isValid()
				? StringTable::getStringView(type_name_handle)
				: std::string_view{"<unknown>"};
			throw InternalError("typeid: unable to resolve type_info symbol for operand type '" + std::string(type_name_sv) + "'");
		}
		emitLeaRipRelativeWithRelocation(X64Register::RAX, typeinfo_symbol);
	} else {
			// typeid(expr) - may need runtime lookup for polymorphic types
			// For polymorphic types, RTTI pointer is at vtable[-1]
			// For non-polymorphic types, return compile-time constant

			// Load the expression result (object pointer or addressable named object) into RAX.
		if (const auto* expr_var = std::get_if<TempVar>(&op.operand)) {
			int expr_offset = getStackOffsetFromTempVar(*expr_var);

				// Load object pointer into RAX
			textSectionData.push_back(0x48); // REX.W prefix
			textSectionData.push_back(0x8B); // MOV r64, r/m64
			if (expr_offset >= -128 && expr_offset <= 127) {
				textSectionData.push_back(0x45); // ModR/M: RAX, [RBP + disp8]
				textSectionData.push_back(static_cast<uint8_t>(expr_offset));
			} else {
				textSectionData.push_back(0x85); // ModR/M: RAX, [RBP + disp32]
				for (int j = 0; j < 4; ++j) {
					textSectionData.push_back(static_cast<uint8_t>(expr_offset & 0xFF));
					expr_offset >>= 8;
				}
			}
		} else {
			const VariableKey expr_key = variableKeyOf(op.operand).value();
			const StringHandle expr_name_handle = std::holds_alternative<StringHandle>(expr_key)
				? std::get<StringHandle>(expr_key)
				: StringHandle{};
			[[maybe_unused]] const StackVariableScope& current_scope = variable_scopes.back();
			bool is_global = expr_name_handle.isValid() && isGlobalVariable(expr_name_handle);

			if (is_global) {
				uint32_t reloc_offset = emitLeaRipRelative(X64Register::RAX);
				pending_global_relocations_.push_back({reloc_offset, expr_name_handle, IMAGE_REL_AMD64_REL32});
			} else {
				const VariableInfo* var_info = findVariableInfo(expr_key);
				if (var_info == nullptr) {
					throw InternalError("typeid expression variable not found in current scope");
				}
				int expr_offset = var_info->offset;
				auto ref_info = getIndirectStackInfo(expr_offset);
				if (ref_info.has_value()) {
					emitMovFromFrame(X64Register::RAX, expr_offset);
				} else {
					emitLeaFromFrame(X64Register::RAX, expr_offset);
				}
			}
		}

		if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
				// typeid(*null_polymorphic_ptr) must throw std::bad_typeid.
			emitTestRegReg(X64Register::RAX);
			size_t non_null_object_jump = textSectionData.size();
			emitJumpIfNotZero(0);
			emitCall("__cxa_bad_typeid");
			textSectionData[non_null_object_jump + 1] =
				static_cast<uint8_t>(textSectionData.size() - non_null_object_jump - 2);

				// Load vtable pointer from object (first 8 bytes)
				// MOV RAX, [RAX]
			textSectionData.push_back(0x48); // REX.W prefix
			textSectionData.push_back(0x8B); // MOV r64, r/m64
			textSectionData.push_back(0x00); // ModR/M: RAX, [RAX]

				// Load RTTI pointer from vtable[-1] (8 bytes before vtable)
				// MOV RAX, [RAX - 8]
			textSectionData.push_back(0x48); // REX.W prefix
			textSectionData.push_back(0x8B); // MOV r64, r/m64
			textSectionData.push_back(0x40); // ModR/M: RAX, [RAX + disp8]
			textSectionData.push_back(static_cast<uint8_t>(-8)); // -8 offset
		} else {
				// MSVC's helper expects the original object pointer, not the COL pointer.
			emitMovRegReg(X64Register::RCX, X64Register::RAX);
			emitSubRSP(32);	// Shadow space for Windows x64 calling convention
			emitCall("__RTtypeid");
			emitAddRSP(32);	// Restore stack
		}
	}

		// Store result to stack
	int result_offset = getStackOffsetFromTempVar(op.result);
	textSectionData.push_back(0x48); // REX.W prefix
	textSectionData.push_back(0x89); // MOV r/m64, r64
	if (result_offset >= -128 && result_offset <= 127) {
		textSectionData.push_back(0x45); // ModR/M: [RBP + disp8], RAX
		textSectionData.push_back(static_cast<uint8_t>(result_offset));
	} else {
		textSectionData.push_back(0x85); // ModR/M: [RBP + disp32], RAX
		for (int j = 0; j < 4; ++j) {
			textSectionData.push_back(static_cast<uint8_t>(result_offset & 0xFF));
			result_offset >>= 8;
		}
	}

	regAlloc.reset();
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleDynamicCast(const IrInstruction& instruction) {
		// DynamicCast: Returns nullptr for failed pointer casts, throws for failed reference casts
	auto& op = instruction.getTypedPayload<DynamicCastOp>();

	flushAllDirtyRegisters();

	auto getClassTypeinfoSymbol = [&](TypeIndex type_index, std::string_view fallback_name) -> std::string {
		if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			if (type_index.is_valid()) {
				if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
					if (const StructTypeInfo* struct_info = type_info->getStructInfo()) {
						return writer.get_or_create_class_typeinfo(struct_info);
					}
				}
			}
			if (!fallback_name.empty()) {
				return writer.get_or_create_class_typeinfo(fallback_name);
			}
			return {};
		}
		return {};
	};

	auto getDynamicCastOffsetHint = [&](TypeIndex source_type_index, TypeIndex target_type_index) -> int64_t {
		if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			if (source_type_index == target_type_index) {
				return 0;
			}
			const TypeInfo* target_type_info = tryGetTypeInfo(target_type_index);
			const StructTypeInfo* target_struct_info = target_type_info ? target_type_info->getStructInfo() : nullptr;
			if (!target_struct_info) {
				return -1;
			}

			// Itanium ABI src2dst_offset classification:
			//  >=0 : source is a unique public non-virtual base of target at this offset
			//   -1 : unspecified / runtime must discover relationship
			//   -2 : source is not a public base of target
			//   -3 : source is a multiple public non-virtual base of target
			struct Src2DstOffsetHintState {
				bool saw_public_base = false;
				bool saw_public_virtual_base = false;
				bool saw_non_public_base = false;
				bool saw_unique_public_non_virtual_base = false;
				bool saw_multiple_public_non_virtual_bases = false;
				int64_t unique_public_non_virtual_offset = 0;
			};
			Src2DstOffsetHintState hint_state;
			auto classifySourceBaseRelationship = [&](const auto& self,
													  const StructTypeInfo* current_struct,
													  int64_t current_offset,
													  bool public_path,
													  bool virtual_path) -> void {
				if (!current_struct) {
					return;
				}
				for (const auto& base : current_struct->base_classes) {
					const bool next_public_path = public_path && base.access == AccessSpecifier::Public;
					const bool next_virtual_path = virtual_path || base.is_virtual;
					int64_t base_offset = current_offset + static_cast<int64_t>(base.offset);
					if (base.type_index == source_type_index) {
						if (!next_public_path) {
							hint_state.saw_non_public_base = true;
						} else if (next_virtual_path) {
							hint_state.saw_public_base = true;
							hint_state.saw_public_virtual_base = true;
						} else if (!hint_state.saw_unique_public_non_virtual_base) {
							hint_state.saw_public_base = true;
							hint_state.saw_unique_public_non_virtual_base = true;
							hint_state.unique_public_non_virtual_offset = base_offset;
						} else {
							hint_state.saw_public_base = true;
							hint_state.saw_multiple_public_non_virtual_bases = true;
						}
						continue;
					}
					const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index);
					const StructTypeInfo* base_struct_info = base_type_info ? base_type_info->getStructInfo() : nullptr;
					self(self, base_struct_info, base_offset, next_public_path, next_virtual_path);
				}
			};
			classifySourceBaseRelationship(classifySourceBaseRelationship, target_struct_info, 0, true, false);
			if (hint_state.saw_multiple_public_non_virtual_bases) {
				return -3;
			}
			if (hint_state.saw_unique_public_non_virtual_base && !hint_state.saw_public_virtual_base) {
				return hint_state.unique_public_non_virtual_offset;
			}
			if (!hint_state.saw_public_base) {
				return -2;
			}
			return -1;
		}
		return -1;
	};

		// Platform-specific runtime implementations:
		//
		// ELF/Linux: __dynamic_cast(src_ptr, src_rtti, dst_rtti, offset_hint)
		//   - Standard Itanium C++ ABI runtime from libstdc++
		//   - Returns adjusted pointer on success, nullptr on failure
		//
		// Windows/COFF: __RTDynamicCast(src_ptr, vfDelta, src_type, dst_type, isReference)
		//   - MSVC runtime from CRT
		//   - Returns adjusted pointer on success, nullptr on failure
		//   - Handles multi-level inheritance, VMI hierarchies, and cross-casts
		//   - Uses ??_R0 Type Descriptors for RTTI comparison

	int result_offset = getStackOffsetFromTempVar(op.result);

		// Step 1: Load source pointer from stack
	int source_offset = getStackOffsetFromTempVar(op.source);
	emitMovFromFrame(X64Register::RAX, source_offset);

		// Same-type dynamic_cast is an identity conversion.
	if (op.source_type_index == op.target_type_index) {
		emitMovToFrameSized(
			SizedRegister{X64Register::RAX, 64, false},
			SizedStackSlot{result_offset, 64, false});
		regAlloc.reset();
		return;
	}

	// dynamic_cast<void*>(expr) — C++20 [expr.dynamic.cast]/7:
	// Returns a pointer to the most-derived complete object.
	if (op.target_type_index.category() == TypeCategory::Void) {
		if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			emitMovRegReg(X64Register::RDI, X64Register::RAX);
				// null check: if src == null, return null
			emitTestRegReg(X64Register::RDI);
			textSectionData.push_back(0x0F);
			textSectionData.push_back(0x84);
			size_t vc_null_check = textSectionData.size();
			textSectionData.push_back(0x00); textSectionData.push_back(0x00);
			textSectionData.push_back(0x00); textSectionData.push_back(0x00);
				// RAX = *RDI  (vptr = first 8 bytes of object)
			emitMovFromMemory(X64Register::RAX, X64Register::RDI, 0, 8);
				// RCX = *(RAX - 16)  (offset_to_top at vtable[-2])
			emitMovFromMemory(X64Register::RCX, X64Register::RAX, -16, 8);
				// RDI = RDI + RCX  (complete-object pointer)
			emitAddRegs(textSectionData, X64Register::RDI, X64Register::RCX);
			emitMovToFrameSized(SizedRegister{X64Register::RDI, 64, false}, SizedStackSlot{result_offset, 64, false});
			textSectionData.push_back(0xEB); // JMP short past null path
			size_t vc_jmp = textSectionData.size();
			textSectionData.push_back(0x00);
				// null path
			size_t vc_null_target = textSectionData.size();
			int32_t vc_null_delta = static_cast<int32_t>(vc_null_target - vc_null_check - 4);
			textSectionData[vc_null_check + 0] = static_cast<uint8_t>(vc_null_delta & 0xFF);
			textSectionData[vc_null_check + 1] = static_cast<uint8_t>((vc_null_delta >> 8) & 0xFF);
			textSectionData[vc_null_check + 2] = static_cast<uint8_t>((vc_null_delta >> 16) & 0xFF);
			textSectionData[vc_null_check + 3] = static_cast<uint8_t>((vc_null_delta >> 24) & 0xFF);
			emitXorRegReg(X64Register::RDI);
			emitMovToFrameSized(SizedRegister{X64Register::RDI, 64, false}, SizedStackSlot{result_offset, 64, false});
			size_t vc_end = textSectionData.size();
			int8_t vc_jmp_delta = static_cast<int8_t>(vc_end - vc_jmp - 1);
			textSectionData[vc_jmp] = static_cast<uint8_t>(vc_jmp_delta);
		} else {
			// __RTCastToVoid handles null internally (returns nullptr), so no
			// explicit null guard is needed on the COFF/Windows path.
			emitMovRegReg(X64Register::RCX, X64Register::RAX);
			emitSubRSP(32);
			emitCall("__RTCastToVoid");
			emitAddRSP(32);
			emitMovToFrameSized(
				SizedRegister{X64Register::RAX, 64, false},
				SizedStackSlot{result_offset, 64, false});
		}
		regAlloc.reset();
		return;
	}

		// Step 3: Check if source pointer is null
	emitTestRegReg(X64Register::RAX);

		// JZ to null_result (if source is null, return null)
	textSectionData.push_back(0x0F); // Two-byte opcode prefix
	textSectionData.push_back(0x84); // JZ rel32
	size_t null_check_offset = textSectionData.size();
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);

		// Step 4: Load the platform RTTI arguments.
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			// Linux: __dynamic_cast(source_ptr, source_rtti, target_rtti, offset_hint)
		std::string source_typeinfo_symbol = getClassTypeinfoSymbol(op.source_type_index, {});
		std::string target_typeinfo_symbol = getClassTypeinfoSymbol(op.target_type_index, op.target_type_name);
		if (source_typeinfo_symbol.empty() || target_typeinfo_symbol.empty()) {
			throw InternalError("dynamic_cast requires emitted class RTTI symbols");
		}
		emitMovRegReg(X64Register::RDI, X64Register::RAX);
		emitLeaRipRelativeWithRelocation(X64Register::RSI, source_typeinfo_symbol);
		emitLeaRipRelativeWithRelocation(X64Register::RDX, target_typeinfo_symbol);
		emitMovImm64(X64Register::RCX, static_cast<uint64_t>(getDynamicCastOffsetHint(op.source_type_index, op.target_type_index)));
	} else {
			// Windows/COFF: __RTDynamicCast(src_ptr, vfDelta, src_type, target_type, isReference)
			// Parameters: RCX=src_ptr, RDX=vfDelta, R8=src_type, R9=target_type, stack=isReference

			// Get source type name from TypeIndex
		std::string_view source_type_name;
		if (op.source_type_index.is_valid()) {
			if (const TypeInfo* source_type_info = tryGetTypeInfo(op.source_type_index)) {
				if (const StructTypeInfo* source_struct_info = source_type_info->getStructInfo()) {
					source_type_name = StringTable::getStringView(source_struct_info->name);
				}
			}
		}
		if (source_type_name.empty()) {
			throw InternalError("dynamic_cast requires valid source class type");
		}

			// Get source and target type descriptor symbols
		if (op.target_type_name.empty()) {
			throw InternalError("dynamic_cast requires valid target class type");
		}
		std::string source_type_desc = writer.get_or_create_type_descriptor(source_type_name, op.source_type_index);
		std::string target_type_desc = writer.get_or_create_type_descriptor(op.target_type_name, op.target_type_index);

			// RCX: src_ptr (already in RAX, move to RCX)
		emitMovRegReg(X64Register::RCX, X64Register::RAX);

			// RDX: vfDelta (0 for now - would need vtable offset calculation for complex hierarchies)
			// XOR RDX, RDX to zero it
		emitXorRegReg(X64Register::RDX);

			// R8: src_type (pointer to source ??_R0 Type Descriptor)
		emitLeaRipRelativeWithRelocation(X64Register::R8, source_type_desc);

			// R9: target_type (pointer to target ??_R0 Type Descriptor)
		emitLeaRipRelativeWithRelocation(X64Register::R9, target_type_desc);

			// Stack parameter: isReference (1 for reference cast, 0 for pointer cast)
			// Note: This goes on the stack after shadow space (at [RSP+32])
	}

		// Step 7: Call the platform runtime.
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
		emitCall("__dynamic_cast");
	} else {
		emitSubRSP(40);	// Shadow space (32) + 5th parameter (8)
		uint32_t is_ref_value = op.is_reference ? 1 : 0;
		emitMovImmToRSPDisp8(32, is_ref_value);
		emitCall("__RTDynamicCast");
		emitAddRSP(40);	// Restore stack
	}

		// Step 8: Check return value (both platforms now return pointer in RAX)
	emitTestRegReg(X64Register::RAX);

		// JZ to null_result (if check failed, return null)
	textSectionData.push_back(0x0F); // Two-byte opcode prefix
	textSectionData.push_back(0x84); // JZ rel32
	size_t check_failed_offset = textSectionData.size();
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);

		// Step 9: Cast succeeded - store result pointer from RAX
	emitMovToFrameSized(
		SizedRegister{X64Register::RAX, 64, false},
		SizedStackSlot{result_offset, 64, false});

	textSectionData.push_back(0xEB); // JMP rel8
	size_t success_jmp_offset = textSectionData.size();
	textSectionData.push_back(0x00); // Placeholder

		// null_result label:
	size_t null_result_offset = textSectionData.size();

		// Check if this is a reference cast (needs to throw exception on failure)
	if (op.is_reference) {
			// For reference casts, throw std::bad_cast instead of returning nullptr
		if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			// ELF: __dynamic_cast returns nullptr on failure, so we need to throw explicitly
			emitCall("__cxa_bad_cast");
			// Note: We don't restore RSP or add code after this because __cxa_bad_cast never returns
		} else {
			// Windows: __RTDynamicCast with isReference=1 already throws std::bad_cast internally,
			// so this path is unreachable. Emit a trap instruction as a safeguard.
			// INT3 (debugger breakpoint/trap)
			textSectionData.push_back(0xCC);
		}
	} else {
			// For pointer casts, return nullptr
			// XOR RAX, RAX  ; set result to nullptr
		textSectionData.push_back(0x48); // REX.W prefix
		textSectionData.push_back(0x31); // XOR r64, r64
		textSectionData.push_back(0xC0); // ModR/M: RAX, RAX
	}

		// Step 10: Store the null/failure result to the stack
	emitMovToFrameSized(
		SizedRegister{X64Register::RAX, 64, false},	// source: 64-bit register
		SizedStackSlot{result_offset, 64, false}	 // dest: 64-bit for pointer
	);

		// end label:
	size_t end_offset = textSectionData.size();

		// Patch jump offsets
	int32_t null_check_delta = static_cast<int32_t>(null_result_offset - null_check_offset - 4);
	textSectionData[null_check_offset + 0] = static_cast<uint8_t>(null_check_delta & 0xFF);
	textSectionData[null_check_offset + 1] = static_cast<uint8_t>((null_check_delta >> 8) & 0xFF);
	textSectionData[null_check_offset + 2] = static_cast<uint8_t>((null_check_delta >> 16) & 0xFF);
	textSectionData[null_check_offset + 3] = static_cast<uint8_t>((null_check_delta >> 24) & 0xFF);

	int32_t check_failed_delta = static_cast<int32_t>(null_result_offset - check_failed_offset - 4);
	textSectionData[check_failed_offset + 0] = static_cast<uint8_t>(check_failed_delta & 0xFF);
	textSectionData[check_failed_offset + 1] = static_cast<uint8_t>((check_failed_delta >> 8) & 0xFF);
	textSectionData[check_failed_offset + 2] = static_cast<uint8_t>((check_failed_delta >> 16) & 0xFF);
	textSectionData[check_failed_offset + 3] = static_cast<uint8_t>((check_failed_delta >> 24) & 0xFF);

	int8_t success_jmp_delta = static_cast<int8_t>(end_offset - success_jmp_offset - 1);
	textSectionData[success_jmp_offset] = static_cast<uint8_t>(success_jmp_delta);

	regAlloc.reset();
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::spillAndInvalidateRegisterForManualOverwrite(X64Register target_reg) {
	auto& reg_info = regAlloc.registers[static_cast<size_t>(target_reg)];
	if (reg_info.isDirty && reg_info.stackVariableOffset != INT_MIN) {
		if (reg_info.stackVariableOffset < variable_scopes.back().scope_stack_space) {
			variable_scopes.back().scope_stack_space = reg_info.stackVariableOffset;
		}

		int spill_size_in_bits = reg_info.size_in_bits.is_set() ? reg_info.size_in_bits.value : 64;
		emitMovToFrameSized(
			SizedRegister{target_reg, 64, false},
			SizedStackSlot{reg_info.stackVariableOffset, spill_size_in_bits, false});
	}

	regAlloc.invalidateRegister(target_reg);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleGlobalVariableDecl(const IrInstruction& instruction) {
		// Extract typed payload
	const GlobalVariableDeclOp& op = std::any_cast<const GlobalVariableDeclOp&>(instruction.getTypedPayload());

		// Store global variable info for later use
	GlobalVariableInfo global_info;
	global_info.name = op.var_name;
	global_info.type_index = op.type_index;
	global_info.is_initialized = op.is_initialized;
	global_info.size_in_bytes = (op.size_in_bits.value / 8) * op.element_count;
	global_info.reloc_target = op.reloc_target;
	global_info.reloc_addend = op.reloc_addend;
	global_info.data_relocations = op.data_relocations;
	global_info.is_rodata = op.is_rodata;
	global_info.is_extern_only = op.is_extern_only;
	global_info.is_selectany = op.is_selectany;

		// Copy raw init data if present
	if (op.is_initialized) {
		global_info.init_data = op.init_data;
	}

	global_variables_.push_back(global_info);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleGlobalLoad(const IrInstruction& instruction) {
		// BUGFIX: GlobalLoad requires a function context for stack allocation.
		// If we're outside a function (e.g., in global initializer context), skip this instruction.
		// This can happen when the IR generator emits GlobalLoad for built-in function references
		// that appear in global variable initializers.
	if (variable_scopes.empty()) {
			// Extract the global name to provide a better diagnostic
		const GlobalLoadOp& op = std::any_cast<const GlobalLoadOp&>(instruction.getTypedPayload());
		std::string_view global_name = StringTable::getStringView(op.getGlobalName());

			// Silently skip builtin functions - they are expected to be evaluated at compile time
			// but can end up here when templates are instantiated with dependent arguments
		if (global_name.starts_with("__builtin")) {
			FLASH_LOG(Codegen, Debug, "Skipping GlobalLoad for builtin '", global_name, "' outside function context");
			return;
		}

		FLASH_LOG(Codegen, Warning, "GlobalLoad instruction for '", global_name, "' found outside function context - skipping");
		return;
	}

		// Extract typed payload - all GlobalLoad instructions use typed payloads
	const GlobalLoadOp& op = std::any_cast<const GlobalLoadOp&>(instruction.getTypedPayload());

	TempVar result_temp = std::get<TempVar>(op.result.value);
	StringHandle global_name_handle = op.getGlobalName();
	int size_in_bits = op.result.size_in_bits.value;
	TypeCategory result_type = op.result.typeEnum();
	bool is_floating_point = (result_type == TypeCategory::Float || result_type == TypeCategory::Double);
	bool is_float = (result_type == TypeCategory::Float);

		// BUGFIX: Before using RAX or XMM0, flush them if they hold dirty data
		// This prevents overwriting intermediate results in chained operations
	X64Register target_reg = is_floating_point ? X64Register::XMM0 : X64Register::RAX;
	spillAndInvalidateRegisterForManualOverwrite(target_reg);

		// Load the global value/address using RIP-relative addressing
	uint32_t reloc_offset;
	if (op.is_array) {
			// For arrays: use LEA to get the address of the global
		reloc_offset = emitLeaRipRelative(X64Register::RAX);
	} else if (is_floating_point) {
			// For floating-point scalars: use MOVSD/MOVSS to load into XMM0
		reloc_offset = emitFloatMovRipRelative(X64Register::XMM0, is_float);
	} else {
			// For integer scalars: load the value using MOV
		reloc_offset = emitMovRipRelative(X64Register::RAX, size_in_bits);
	}

		// Add a pending relocation for this global variable reference
	pending_global_relocations_.push_back({reloc_offset, global_name_handle, IMAGE_REL_AMD64_REL32});

		// Store the loaded value/address to the stack
	int result_offset = allocateStackSlotForTempVar(result_temp.var_number);

	if (is_floating_point && !op.is_array) {
			// For floating-point: use emitFloatMovToFrame
		emitFloatMovToFrame(X64Register::XMM0, result_offset, is_float);
	} else {
			// For integers/pointers: use emitMovToFrameBySize
		int store_size = op.is_array ? 64 : size_in_bits;
		emitMovToFrameBySize(X64Register::RAX, result_offset, store_size);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleGlobalStore(const IrInstruction& instruction) {
		// Format: [global_name, source_temp]
	assert(instruction.getOperandCount() == 2 && "GlobalStore must have exactly 2 operands");

	StringHandle global_name = instruction.getOperandAs<StringHandle>(0);
	TempVar source_temp = instruction.getOperandAs<TempVar>(1);

		// Determine the size and type of the global variable
		// We need to look it up in the global variables vector
	const GlobalVariableInfo* global_info = nullptr;
	for (const auto& global : global_variables_) {
		if (global.name == global_name) {
			global_info = &global;
			break;
		}
	}

	if (!global_info) {
		FLASH_LOG(Codegen, Error, "Global variable not found: ", global_name);
		throw InternalError("Global variable not found during GlobalStore");
		return;
	}

	int size_in_bits = static_cast<int>(global_info->size_in_bytes * 8);
	TypeCategory var_type = global_info->varType();
	bool is_floating_point = (var_type == TypeCategory::Float || var_type == TypeCategory::Double);
	bool is_float = (var_type == TypeCategory::Float);

		// Load the source value from stack into a register
	int source_offset = getStackOffsetFromTempVar(source_temp);

	if (is_floating_point) {
			// Load floating-point value into XMM0
		emitFloatMovFromFrame(X64Register::XMM0, source_offset, is_float);
			// Store to global using RIP-relative addressing
		uint32_t reloc_offset = emitFloatMovRipRelativeStore(X64Register::XMM0, is_float);
		pending_global_relocations_.push_back({reloc_offset, global_name, IMAGE_REL_AMD64_REL32});
	} else {
			// Load integer value into RAX
		emitMovFromFrameBySize(X64Register::RAX, source_offset, size_in_bits);
			// Store to global using RIP-relative addressing
		uint32_t reloc_offset = emitMovRipRelativeStore(X64Register::RAX, size_in_bits);
		pending_global_relocations_.push_back({reloc_offset, global_name, IMAGE_REL_AMD64_REL32});
	}
}

template <class TWriterClass>
std::optional<int64_t> IrToObjConverter<TWriterClass>::findBaseOffsetWithinDerived(TypeIndex base_type, TypeIndex derived_type) const {
	const DerivedBaseConversionInfo conversion =
		classifyDerivedBaseConversion(derived_type, base_type);
	if (conversion.kind != DerivedBaseConversionKind::UniquePublicNonVirtual)
		return std::nullopt;
	const std::optional<int64_t> published_offset =
		tryFindPublishedDerivedBaseOffset(requireFrontendContext().canonicalTypes(), derived_type, base_type);
	if (!published_offset.has_value()) {
		throw InternalError("Derived-to-base pointer adjustment is missing its published offset");
	}
	return published_offset;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitDerivedToBasePointerAdjust(X64Register ptr_reg, TypeIndex base_type, TypeIndex derived_type) {
	if (!base_type.isStruct() || !derived_type.isStruct() || base_type == derived_type)
		return;
	const DerivedBaseConversionInfo conversion =
		classifyDerivedBaseConversion(derived_type, base_type);
	if (conversion.kind == DerivedBaseConversionKind::Ambiguous)
		throw InternalError("Ambiguous derived-to-base pointer conversion");
	if (conversion.kind == DerivedBaseConversionKind::Inaccessible)
		throw InternalError("Cannot convert to an inaccessible base class");
	if (conversion.kind == DerivedBaseConversionKind::PublicVirtual) {
		const std::optional<uint32_t> published_virtual_base_index = tryFindPublishedVirtualBaseIndex(
			requireFrontendContext().canonicalTypes(), derived_type, base_type);
		if (!published_virtual_base_index.has_value()) {
			throw InternalError("Finalized virtual-base pointer conversion is missing its published ABI index");
		}
		emitVirtualBasePointerAdjust(ptr_reg, base_type, derived_type, *published_virtual_base_index, VirtualBaseAdjustOp::BaseResolution::Checked);
		return;
	}
	if (auto offset = findBaseOffsetWithinDerived(base_type, derived_type)) {
		if (*offset != 0) {
			FLASH_LOG(Codegen, Debug, "Derived-to-base pointer adjustment: +", *offset, " bytes");
			emitTestRegReg(ptr_reg);
			const uint32_t skip_adjustment_patch = emitJumpIfZeroRel32Placeholder();
			emitAddImmToReg(textSectionData, ptr_reg, static_cast<int64_t>(*offset));
			patchRel32(skip_adjustment_patch, static_cast<uint32_t>(textSectionData.size()));
		}
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitVirtualBasePointerAdjust(
	X64Register ptr_reg, TypeIndex base_type, TypeIndex derived_type, size_t virtual_base_index, VirtualBaseAdjustOp::BaseResolution base_resolution) {
	if (!base_type.isStruct() || !derived_type.isStruct() || base_type == derived_type) {
		throw InternalError("Virtual-base pointer adjustment requires distinct struct types");
	}
	if (base_resolution == VirtualBaseAdjustOp::BaseResolution::Checked) {
		const DerivedBaseConversionInfo conversion = classifyDerivedBaseConversion(derived_type, base_type);
		if (conversion.kind == DerivedBaseConversionKind::Ambiguous)
			throw InternalError("Ambiguous derived-to-base pointer conversion");
		if (conversion.kind == DerivedBaseConversionKind::Inaccessible)
			throw InternalError("Cannot convert to an inaccessible base class");
		if (conversion.kind != DerivedBaseConversionKind::PublicVirtual)
			throw InternalError("Virtual-base pointer adjustment reached a non-virtual conversion");
	}

	const TypeInfo* derived_type_info = tryGetTypeInfo(derived_type);
	const StructTypeInfo* derived_struct_info =
		derived_type_info ? derived_type_info->getStructInfo() : nullptr;
	if (!derived_struct_info) {
		throw InternalError("Virtual-base pointer adjustment is missing derived struct metadata");
	}
	const std::optional<uint32_t> published_virtual_base_index = tryFindPublishedVirtualBaseIndex(
		requireFrontendContext().canonicalTypes(), derived_type, base_type);
	if (!published_virtual_base_index.has_value() || *published_virtual_base_index != virtual_base_index) {
		throw InternalError("Virtual-base pointer adjustment has an invalid published ABI index");
	}

	// [conv.ptr] preserves a null pointer during a derived-to-base conversion.
	// The runtime table is only consulted for a non-null object pointer.
	emitTestRegReg(ptr_reg);
	const uint32_t skip_adjustment_patch = emitJumpIfZeroRel32Placeholder();
	X64Register table_reg = allocateRegisterWithSpilling(ptr_reg);
	// Polymorphic objects use the ABI vtable prefix.  Non-polymorphic objects
	// use the compiler-owned table pointer stored at the runtime-dispatch slot.
	emitMovFromMemory(table_reg, ptr_reg, 0, sizeof(void*));
	int32_t table_entry_offset = 0;
	if (derived_struct_info->has_vtable) {
		// Itanium: vbase[i] is vtable[-(3+i)].
		// MSVC: the COL pointer occupies vtable[-1], so vbase[i] is
		// vtable[-(2+i)].
		const int64_t entry_offset = std::is_same_v<TWriterClass, ElfFileWriter>
			? -static_cast<int64_t>((3 + virtual_base_index) * sizeof(void*))
			: -static_cast<int64_t>((2 + virtual_base_index) * sizeof(void*));
		if (entry_offset < std::numeric_limits<int32_t>::min() ||
			entry_offset > std::numeric_limits<int32_t>::max()) {
			throw InternalError("Virtual-base vtable entry offset exceeds codegen range");
		}
		table_entry_offset = static_cast<int32_t>(entry_offset);
	} else {
		const uint64_t entry_offset = static_cast<uint64_t>(virtual_base_index) * sizeof(void*);
		if (entry_offset > std::numeric_limits<int32_t>::max()) {
			throw InternalError("Virtual-base table entry offset exceeds codegen range");
		}
		table_entry_offset = static_cast<int32_t>(entry_offset);
	}
	emitMovFromMemory(table_reg, table_reg, table_entry_offset, sizeof(void*));
	emitAddRegs(textSectionData, ptr_reg, table_reg);
	regAlloc.release(table_reg);
	patchRel32(skip_adjustment_patch, static_cast<uint32_t>(textSectionData.size()));
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleInitLocalConstruction(const IrInstruction& instruction) {
	const LocalConstructionOp& op = instruction.getTypedPayload<LocalConstructionOp>();
	if (construction_flag_offsets_.find(op.local_id.value) == construction_flag_offsets_.end()) {
		throw InternalError("Construction tracking local has no reserved frame flag");
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleMarkConstructed(const IrInstruction& instruction) {
	const LocalConstructionOp& op = instruction.getTypedPayload<LocalConstructionOp>();
	const auto flag_it = construction_flag_offsets_.find(op.local_id.value);
	if (flag_it == construction_flag_offsets_.end()) {
		throw InternalError("Constructed local has no reserved frame flag");
	}
	emitMovDwordImmToFrame(flag_it->second, 1);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleVariableDecl(const IrInstruction& instruction) {
		// Extract typed payload
	const VariableDeclOp& op = std::any_cast<const VariableDeclOp&>(instruction.getTypedPayload());

		// Get variable name as StringHandle
	StringHandle var_name_handle = op.var_name;
	// Debug information and diagnostics use the declared spelling; a shadowing
	// declaration carries a frame name that is not the source spelling.
	StringHandle declared_name_handle = op.declared_name.isValid() ? op.declared_name : var_name_handle;

	TypeCategory var_type = op.opType();
	StackVariableScope& current_scope = variable_scopes.back();
	const VariableInfo* var_info = (op.local_id.value != 0)
		? findVariableInfo(op.local_id)
		: findVariableInfo(var_name_handle);
	assert(var_info != nullptr);

	bool is_reference = op.is_reference();
	bool is_rvalue_reference = op.is_rvalue_reference();
	[[maybe_unused]] bool is_array = op.is_array;
	bool is_initialized = op.initializer.has_value();

	FLASH_LOG(Codegen, Debug, "handleVariableDecl: var='", declared_name_handle, "', is_reference=", is_reference, ", pointer_depth=", op.pointer_depth.value, ", offset=", var_info->offset, ", is_initialized=", is_initialized, ", type=", static_cast<int>(var_type));

	if (!op.is_nrvo_candidate) {
		nrvo_local_offsets_.erase(var_info->offset);
	}
	if (op.is_nrvo_candidate) {
		auto return_slot_it = variable_scopes.back().variables.find(StringTable::getOrInternStringHandle("__return_slot"));
		if (return_slot_it == variable_scopes.back().variables.end()) {
			throw InternalError("NRVO variable has no hidden return slot");
		}
		setReferenceInfo(var_info->offset, op.type_index, op.size_in_bits.value, false, TempVar{0});
		nrvo_local_offsets_.insert(var_info->offset);
		X64Register pointer_reg = allocateRegisterWithSpilling();
		emitMovFromFrame(pointer_reg, return_slot_it->second.offset);
		emitMovToFrame(pointer_reg, var_info->offset, 64);
		regAlloc.release(pointer_reg);
		return;
	}

	// Stack slots can be reused across disjoint scopes/catches. If a previous occupant
	// of this slot was a reference, stale metadata would cause later by-value variables
	// at the same offset to be treated as pointers. Clear that before handling any
	// non-reference declaration that reuses the slot.
	if (!is_reference) {
		indirect_stack_info_.erase(var_info->offset);
		tempvar_indirect_stack_info_.erase(var_info->offset);
	}

	if (is_reference) {
		const int value_size_bits = op.referenced_value_size_in_bits.value;
		if (value_size_bits <= 0) {
			throw InternalError("Reference VariableDeclOp is missing its referenced value size");
		}

		setReferenceInfo(var_info->offset, op.type_index, value_size_bits, is_rvalue_reference, TempVar{0});
		int32_t dst_offset = var_info->offset;
		X64Register pointer_reg = allocateRegisterWithSpilling();
		bool pointer_initialized = false;
		if (is_initialized) {
				// For reference initialization from typed payload
				// We need to handle TempVar or string_view in the initializer value
			const TypedValue& init = op.initializer.value();
			if (std::holds_alternative<TempVar>(init.value)) {
				auto temp_var = std::get<TempVar>(init.value);
				int src_offset = getStackOffsetFromTempVar(temp_var, init.size_in_bits.value);
				FLASH_LOG(Codegen, Debug, "Reference init from TempVar: src_offset=", src_offset,
						  " init.ir_type=", static_cast<int>(init.effectiveIrType()),
						  " init.size_in_bits=", init.size_in_bits);
					// Check if source is itself a pointer/reference - if so, load the value
					// Otherwise, take the address
				auto src_ref_info = getReferenceInfo(temp_var, src_offset);
				if (src_ref_info.has_value()) {
						// Source is a reference - copy the pointer value
					FLASH_LOG(Codegen, Debug, "Source uses indirect storage, using MOV");
					emitMovFromFrame(pointer_reg, src_offset);
				} else {
						// Determine MOV vs LEA from the explicit ValueStorage annotation on the initializer.
					const bool is_likely_pointer = (init.storage == ValueStorage::ContainsAddress);
					FLASH_LOG(Codegen, Debug, "is_likely_pointer=", is_likely_pointer,
							  " storage=", static_cast<int>(init.storage));
					if (is_likely_pointer) {
							// Load the pointer value
						emitMovFromFrame(pointer_reg, src_offset);
					} else {
							// Load address of the source variable (materialise temporary)
						emitLeaFromFrame(pointer_reg, src_offset);
					}
				}
				pointer_initialized = true;
			} else if (std::holds_alternative<StringHandle>(init.value) || std::holds_alternative<LocalVarId>(init.value)) {
				const VariableKey rvalue_key = variableKeyOf(init.value).value();
				const VariableInfo* src_info = findVariableInfo(rvalue_key);
				if (src_info != nullptr) {
						// Check if source is a reference
					auto src_ref_info = getIndirectStackInfo(src_info->offset);
					if (src_ref_info.has_value()) {
							// Source is a reference - copy the pointer value
						FLASH_LOG(Codegen, Debug, "Using MOV (source is reference)");
						emitMovFromFrame(pointer_reg, src_info->offset);
					} else {
							// Named variable: take its address via LEA.
							// This is correct for all types including pointer variables
							// (int*& pr = p; needs the address OF p, not p's value).
						FLASH_LOG(Codegen, Debug, "Using LEA (named variable)");
						emitLeaFromFrame(pointer_reg, src_info->offset);
					}
					pointer_initialized = true;
				} else if (const auto* global_name = std::get_if<StringHandle>(&init.value)) {
					// A namespace-scope lvalue binds to its global storage.
					FLASH_LOG(Codegen, Debug, "Using LEA (global variable)");
					const uint32_t reloc_offset = emitLeaRipRelative(pointer_reg);
					pending_global_relocations_.push_back({reloc_offset, *global_name, IMAGE_REL_AMD64_REL32});
					pointer_initialized = true;
				}
			} else if (std::holds_alternative<unsigned long long>(init.value) ||
					   std::holds_alternative<double>(init.value)) {
					// Literal initializer for reference: materialize a temporary.
					// C++ allows binding rvalue references and const lvalue references
					// to literals (e.g., int&& rr = 42; const int& cr = 42;) by
					// extending the lifetime of a temporary.
				int lit_size = op.referenced_value_size_in_bits.value;
				if (lit_size <= 0) {
					throw InternalError("Reference literal is missing its referenced value size");
				}
				int lit_bytes = (lit_size + 7) / 8;
				lit_bytes = (lit_bytes + 7) & ~7;  // 8-byte aligned

					// Allocate hidden stack space for the temporary
				next_temp_var_offset_ += lit_bytes;
				int32_t temp_offset = -(static_cast<int32_t>(current_function_named_vars_size_) + next_temp_var_offset_);
				if (temp_offset < variable_scopes.back().scope_stack_space)
					variable_scopes.back().scope_stack_space = temp_offset;

					// Store the literal value into the temporary
				X64Register lit_reg = allocateRegisterWithSpilling();
				if (std::holds_alternative<double>(init.value)) {
					double value = std::get<double>(init.value);
					uint64_t bits;
					if (var_type == TypeCategory::Float) {
						float fv = static_cast<float>(value);
						uint32_t fb;
						std::memcpy(&fb, &fv, sizeof(fb));
						emitMovDwordImmToFrame(temp_offset, fb);
					} else {
						std::memcpy(&bits, &value, sizeof(bits));
						emitMovImm64(lit_reg, bits);
						emitMovToFrameSized(
							SizedRegister{lit_reg, 64, false},
							SizedStackSlot{temp_offset, lit_size, false});
					}
				} else {
					uint64_t value = std::get<unsigned long long>(init.value);
					emitMovImm64(lit_reg, value);
					emitMovToFrameSized(
						SizedRegister{lit_reg, 64, false},
						SizedStackSlot{temp_offset, lit_size, isSignedType(var_type)});
				}
				regAlloc.release(lit_reg);

					// Take address of the temporary
				FLASH_LOG(Codegen, Debug, "Materializing temporary for reference literal at offset=", temp_offset);
				emitLeaFromFrame(pointer_reg, temp_offset);
				pointer_initialized = true;
			}
			if (!pointer_initialized) {
				FLASH_LOG(Codegen, Error, "Reference initializer is not an addressable lvalue");
				throw InternalError("Reference initializer must be an lvalue");
			}
		} else {
			moveImmediateToRegister(pointer_reg, 0);
		}
		emitMovToFrame(pointer_reg, dst_offset, 64);
		regAlloc.release(pointer_reg);
		return;
	}

	X64Register allocated_reg_val = X64Register::RAX; // Default

	if (is_initialized) {
		auto dst_offset = var_info->offset;
		const TypedValue& init = op.initializer.value();
		auto loadReferenceSourceIntoRegister = [&](X64Register dest_reg, int32_t source_stack_offset, int source_value_size_bits, bool is_float) {
			if (source_value_size_bits <= 0) {
				source_value_size_bits = op.size_in_bits.value;
			}
			X64Register ptr_reg = allocateRegisterWithSpilling(dest_reg);
			emitMovFromFrame(ptr_reg, source_stack_offset);
			if (is_float) {
				emitFloatMovFromMemory(dest_reg, ptr_reg, 0, source_value_size_bits == 32);
			} else {
				emitMovFromMemory(dest_reg, ptr_reg, 0, (source_value_size_bits + 7) / 8);
			}
			regAlloc.release(ptr_reg);
		};

			// Check if the initializer is a literal value
		bool is_literal = std::holds_alternative<unsigned long long>(init.value) ||
						  std::holds_alternative<double>(init.value);

		if (is_literal) {
			if (std::holds_alternative<double>(init.value)) {
					// Handle double/float literals
				double value = std::get<double>(init.value);

				FLASH_LOG(Codegen, Debug, "Initializing ", (var_type == TypeCategory::Float ? "float" : "double"), " literal: ", value);

					// Convert double to bit pattern
				uint64_t bits;

					// If the variable type is Float (32-bit), convert the double to float first
				if (var_type == TypeCategory::Float) {
					float float_value = static_cast<float>(value);
					uint32_t float_bits;
					std::memcpy(&float_bits, &float_value, sizeof(float_bits));

					FLASH_LOG(Codegen, Debug, "Storing float immediate to [RBP+", dst_offset, "], bits=0x", std::hex, float_bits, std::dec);

						// For 32-bit floats, store immediate directly to memory
						// This is more efficient and avoids register allocation
					emitMovDwordImmToFrame(dst_offset, float_bits);
				} else {
						// For 64-bit doubles, load into GPR then store to memory
					std::memcpy(&bits, &value, sizeof(bits));

					FLASH_LOG(Codegen, Debug, "Storing double via GPR to [RBP+", dst_offset, "], bits=0x", std::hex, bits, std::dec);

						// Allocate a GPR temporarily
					allocated_reg_val = allocateRegisterWithSpilling();

						// MOV reg, imm64 (load bit pattern) - use emit function
					emitMovImm64(allocated_reg_val, bits);

						// Store the 64-bit value to stack
					emitMovToFrameSized(
						SizedRegister{allocated_reg_val, 64, false},
						SizedStackSlot{dst_offset, 64, false});

						// Release the register
					regAlloc.release(allocated_reg_val);
				}
			} else if (std::holds_alternative<unsigned long long>(init.value)) {
				uint64_t value = std::get<unsigned long long>(init.value);

					// For integer literals, allocate a register temporarily
				allocated_reg_val = allocateRegisterWithSpilling();

					// MOV reg, imm64 - use emit function
				emitMovImm64(allocated_reg_val, value);

					// Store the value from register to stack (size-aware)
				emitMovToFrameSized(
					SizedRegister{allocated_reg_val, 64, false},	 // source: 64-bit register
					SizedStackSlot{dst_offset, op.size_in_bits.value, isSignedType(op.opType())}	 // dest
				);

					// Release the register since the value is now in the stack
				regAlloc.release(allocated_reg_val);
			}
		} else {
				// Load from memory (TempVar or variable)
				// For non-literal initialization, we don't allocate a register
				// We just copy the value from source to destination on the stack
			int src_offset = 0;
			bool src_is_pointer = false;	 // Track if source is a pointer to the actual data
			std::optional<IndirectStorageInfo> src_ref_info;
			if (std::holds_alternative<TempVar>(init.value)) {
				auto temp_var = std::get<TempVar>(init.value);
				src_offset = getStackOffsetFromTempVar(temp_var, init.size_in_bits.value);
						// Backend lowering must use current-function indirect-storage state here.
						// Frontend TempVar metadata can describe a different function by the time
						// we lower this VariableDecl, which can misclassify inline struct storage
						// (such as large return-slot results) as an indirect pointer source.
				auto ref_info = getIndirectStackInfo(src_offset);
				if (!ref_info.has_value() && init.size_in_bits != SizeInBits{64}) {
					int32_t pointer_src_offset = getStackOffsetFromTempVar(temp_var, 64);
					if (pointer_src_offset != src_offset) {
						auto pointer_ref_info = getIndirectStackInfo(pointer_src_offset);
						if (pointer_ref_info.has_value()) {
							src_offset = pointer_src_offset;
							ref_info = pointer_ref_info;
						}
					}
				}
				if (ref_info.has_value()) {
						// This is a reference - need to dereference it
					src_is_pointer = true;
					src_ref_info = ref_info;
				}
			} else if (std::holds_alternative<StringHandle>(init.value) || std::holds_alternative<LocalVarId>(init.value)) {
				const VariableKey rvalue_key = variableKeyOf(init.value).value();
				const VariableInfo* src_it = findVariableInfo(rvalue_key);
				if (src_it == nullptr) {
					FLASH_LOG(Codegen, Error, "Variable initializer not found in symbol table");
					FLASH_LOG(Codegen, Error, "Available variables in current scope:");
					for (const auto& [name, iter_var] : current_scope.variables) {
						FLASH_LOG(Codegen, Error, "  - ", StringTable::getStringView(name), " at var_info.offset ");
					}
					throw InternalError("Code generation error: variable initializer not found in scope");
				}
				src_offset = src_it->offset;

					// Check if source is an array - for array-to-pointer decay, we need LEA
				if (src_it->is_array) {
						// Source is an array being assigned to a pointer - use LEA to get address
					X64Register addr_reg = allocateRegisterWithSpilling();
					emitLeaFromFrame(addr_reg, src_offset);
					emitMovToFrameSized(
						SizedRegister{addr_reg, 64, false},
						SizedStackSlot{dst_offset, 64, false});
					regAlloc.release(addr_reg);
					return;	// Early return - we've handled this case
				}

				auto named_ref_info = getIndirectStackInfo(src_offset);
				if (named_ref_info.has_value()) {
					src_is_pointer = true;
					src_ref_info = named_ref_info;
				}
			}

			if (op.use_copy_constructor && var_type == TypeCategory::Struct && init.type_index.is_valid()) {
				bool emit_copy_ctor = true;
				if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
					// Catch funclets must not call native-COMDAT copy constructors for
					// objects larger than 8 bytes: those calls crash (0xC0000005) even
					// though the same constructor is safe from the parent function.
					// FH3 has already memcpy'd the catch object into the dispCatchObj
					// slot; fall through to a sized frame copy into the named parameter.
					if (in_catch_funclet_ && op.size_in_bits.value > 64) {
						emit_copy_ctor = false;
					}
				}
				if (emit_copy_ctor && emitSameTypeCopyOrMoveConstructorCall(init.type_index, dst_offset, false, init)) {
					return;
				}
			}

			const bool should_deref_reference_source =
				src_ref_info.has_value() && shouldImplicitlyDeref(src_ref_info.value());
			if (auto src_reg = regAlloc.tryGetStackVariableRegister(src_offset); src_reg.has_value()) {
					// Source value is already in a register (e.g., from function return or arithmetic)
					// Store it directly to the destination stack location
				if (is_floating_point_type(var_type)) {
						// For floating-point types, the value is in an XMM register
						// Use float mov instructions instead of integer mov
					bool is_float = (var_type == TypeCategory::Float);
					if (should_deref_reference_source) {
						loadReferenceSourceIntoRegister(src_reg.value(), src_offset, src_ref_info->value_size_bits.value, is_float);
					}
					emitFloatMovToFrame(src_reg.value(), dst_offset, is_float);
				} else {
						// For integer types, use regular mov
						// Use the actual size from the variable type, not hardcoded 64 bits
					if (should_deref_reference_source) {
						loadReferenceSourceIntoRegister(src_reg.value(), src_offset, src_ref_info->value_size_bits.value, false);
					}
					// Derived-to-base pointer adjustment: add base class offset for non-primary bases.
					// Check is_valid() to skip dynamic_cast results that have TypeIndex with index 0.
					if (op.pointer_depth.is_pointer() && op.type_index.isStruct() &&
						init.type_index.isStruct() && init.type_index.is_valid() && init.type_index != op.type_index) {
						emitDerivedToBasePointerAdjust(src_reg.value(), op.type_index, init.type_index);
					}
					emitMovToFrameSized(
						SizedRegister{src_reg.value(), static_cast<uint8_t>(op.size_in_bits.value), false},
						SizedStackSlot{dst_offset, op.size_in_bits.value, isSignedType(op.opType())});
				}
			} else {
					// Source is on the stack, load it to a temporary register and store to destination
				if (var_type == TypeCategory::Struct && !op.pointer_depth.is_pointer()) {
						// For struct types, copy entire struct using 8-byte chunks
					int struct_size_bytes = (op.size_in_bits.value + 7) / 8;

					FLASH_LOG(Codegen, Info, "==================== STRUCT COPY IN HANDLEVARIABLE ====================");
					FLASH_LOG(Codegen, Info, "size_bytes=", struct_size_bytes, ", src_offset=", src_offset, ", dst_offset=", dst_offset, ", src_is_pointer=", src_is_pointer);

						// Determine actual source address
					int32_t actual_src_offset;
					if (src_is_pointer) {
							// Source is a pointer to the struct - dereference it
							// Load the pointer value into a register
						X64Register ptr_reg = allocateRegisterWithSpilling();
						emitMovFromFrame(ptr_reg, src_offset);
						FLASH_LOG(Codegen, Debug, "Struct copy (via pointer): size_in_bits=", op.size_in_bits, ", size_bytes=", struct_size_bytes, ", ptr_at_offset=", src_offset, ", dst_offset=", dst_offset);

							// Now copy from the address in ptr_reg to dst_offset
							// We need to use memory-to-memory copy via a temporary register
						for (int offset = 0; offset < struct_size_bytes;) {
							if (offset + 8 <= struct_size_bytes) {
									// Copy 8 bytes: load from [ptr_reg + offset], store to [rbp + dst_offset + offset]
								X64Register temp_reg = allocateRegisterWithSpilling();
									// MOV temp_reg, [ptr_reg + offset]
								emitMovFromMemory(temp_reg, ptr_reg, offset, 8);
									// MOV [rbp + dst_offset + offset], temp_reg
								emitMovToFrameSized(
									SizedRegister{temp_reg, 64, false},
									SizedStackSlot{dst_offset + offset, 64, false});
								regAlloc.release(temp_reg);
								offset += 8;
							} else if (offset + 4 <= struct_size_bytes) {
								X64Register temp_reg = allocateRegisterWithSpilling();
								emitMovFromMemory(temp_reg, ptr_reg, offset, 4);
								emitMovToFrameSized(
									SizedRegister{temp_reg, 64, false},
									SizedStackSlot{dst_offset + offset, 32, false});
								regAlloc.release(temp_reg);
								offset += 4;
							} else if (offset + 2 <= struct_size_bytes) {
								X64Register temp_reg = allocateRegisterWithSpilling();
								emitMovFromMemory(temp_reg, ptr_reg, offset, 2);
								emitMovToFrameSized(
									SizedRegister{temp_reg, 64, false},
									SizedStackSlot{dst_offset + offset, 16, false});
								regAlloc.release(temp_reg);
								offset += 2;
							} else if (offset + 1 <= struct_size_bytes) {
								X64Register temp_reg = allocateRegisterWithSpilling();
								emitMovFromMemory(temp_reg, ptr_reg, offset, 1);
								emitMovToFrameSized(
									SizedRegister{temp_reg, 64, false},
									SizedStackSlot{dst_offset + offset, 8, false});
								regAlloc.release(temp_reg);
								offset += 1;
							}
						}
						regAlloc.release(ptr_reg);
					} else {
							// Source is the struct itself on the stack
						actual_src_offset = src_offset;
						FLASH_LOG(Codegen, Debug, "Struct copy (direct): size_in_bits=", op.size_in_bits, ", size_bytes=", struct_size_bytes, ", src_offset=", src_offset, ", dst_offset=", dst_offset);

							// Copy struct using 8-byte chunks, then handle remaining bytes
							// Use an allocated register to avoid clobbering dirty registers
						X64Register copy_reg = allocateRegisterWithSpilling();
						int offset = 0;
						while (offset + 8 <= struct_size_bytes) {
								// Load 8 bytes from source
							emitMovFromFrameSized(
								SizedRegister{copy_reg, 64, false},
								SizedStackSlot{actual_src_offset + offset, 64, false});
								// Store 8 bytes to destination
							emitMovToFrameSized(
								SizedRegister{copy_reg, 64, false},
								SizedStackSlot{dst_offset + offset, 64, false});
							offset += 8;
						}

							// Handle remaining bytes (4, 2, 1)
						if (offset + 4 <= struct_size_bytes) {
							emitMovFromFrameSized(
								SizedRegister{copy_reg, 64, false},
								SizedStackSlot{actual_src_offset + offset, 32, false});
							emitMovToFrameSized(
								SizedRegister{copy_reg, 64, false},
								SizedStackSlot{dst_offset + offset, 32, false});
							offset += 4;
						}
						if (offset + 2 <= struct_size_bytes) {
							emitMovFromFrameSized(
								SizedRegister{copy_reg, 64, false},
								SizedStackSlot{actual_src_offset + offset, 16, false});
							emitMovToFrameSized(
								SizedRegister{copy_reg, 64, false},
								SizedStackSlot{dst_offset + offset, 16, false});
							offset += 2;
						}
						if (offset + 1 <= struct_size_bytes) {
							emitMovFromFrameSized(
								SizedRegister{copy_reg, 64, false},
								SizedStackSlot{actual_src_offset + offset, 8, false});
							emitMovToFrameSized(
								SizedRegister{copy_reg, 64, false},
								SizedStackSlot{dst_offset + offset, 8, false});
						}
						regAlloc.release(copy_reg);
					}
				} else if (is_floating_point_type(var_type) && !op.pointer_depth.is_pointer()) {
						// For floating-point types, use XMM register and float moves
					allocated_reg_val = allocateXMMRegisterWithSpilling();
					bool is_float = (var_type == TypeCategory::Float);
					if (should_deref_reference_source) {
						loadReferenceSourceIntoRegister(allocated_reg_val, src_offset, src_ref_info->value_size_bits.value, is_float);
					} else {
						emitFloatMovFromFrame(allocated_reg_val, src_offset, is_float);
					}
					emitFloatMovToFrame(allocated_reg_val, dst_offset, is_float);
					regAlloc.release(allocated_reg_val);
				} else {
					// For integer types, use GPR and integer moves
					allocated_reg_val = allocateRegisterWithSpilling();
					if (should_deref_reference_source) {
						loadReferenceSourceIntoRegister(allocated_reg_val, src_offset, src_ref_info->value_size_bits.value, false);
					} else {
						emitMovFromFrameBySize(allocated_reg_val, src_offset, op.size_in_bits.value);
					}
						// Derived-to-base pointer adjustment: when initializing B* from a C* where
						// B is a non-primary (non-zero-offset) base of C, add the subobject offset.
					if (op.pointer_depth.is_pointer() && op.type_index.isStruct() &&
						init.type_index.isStruct() && init.type_index.is_valid() && init.type_index != op.type_index) {
						emitDerivedToBasePointerAdjust(allocated_reg_val, op.type_index, init.type_index);
					}
					emitMovToFrameSized(
						SizedRegister{allocated_reg_val, 64, false},
						SizedStackSlot{dst_offset, op.size_in_bits.value, isSignedType(op.opType())});
					regAlloc.release(allocated_reg_val);
				}
			}
		} // end else (not literal)
	} // end if (is_initialized)

		// Add debug information for the local variable
	if (current_function_name_.isValid()) {
		const uint32_t type_index = codeViewTypeIndex(var_type);

		std::vector<CodeView::VariableLocation> locations;
		uint32_t start_offset = static_cast<uint32_t>(textSectionData.size()) - current_function_offset_;

		if (is_initialized) {
			CodeView::VariableLocation loc;
			loc.type = CodeView::VariableLocation::REGISTER;
			loc.offset = var_info->offset;	// Provide stack offset as fallback for DWARF
			loc.start_offset = start_offset;
			loc.length = 100; // Placeholder until lifetime analysis is implemented
			loc.register_code = getX64RegisterCodeViewCode(allocated_reg_val);
			locations.push_back(loc);
		} else {
			CodeView::VariableLocation loc;
			loc.type = CodeView::VariableLocation::STACK_RELATIVE;
			loc.offset = var_info->offset;
			loc.start_offset = start_offset;
			loc.length = 100; // Placeholder
			loc.register_code = 0;
			locations.push_back(loc);
		}

		uint16_t flags = 0;
		writer.add_local_variable(std::string(StringTable::getStringView(declared_name_handle)), type_index, flags, locations);
	}
}

template <class TWriterClass>
uint16_t IrToObjConverter<TWriterClass>::getX64RegisterCodeViewCode(X64Register reg) {
	switch (reg) {
	case X64Register::RAX:
		return 0;
	case X64Register::RCX:
		return 1;
	case X64Register::RDX:
		return 2;
	case X64Register::RBX:
		return 3;
	case X64Register::RSP:
		return 4;
	case X64Register::RBP:
		return 5;
	case X64Register::RSI:
		return 6;
	case X64Register::RDI:
		return 7;
	case X64Register::R8:
		return 8;
	case X64Register::R9:
		return 9;
	case X64Register::R10:
		return 10;
	case X64Register::R11:
		return 11;
	case X64Register::R12:
		return 12;
	case X64Register::R13:
		return 13;
	case X64Register::R14:
		return 14;
	case X64Register::R15:
		return 15;
			// XMM registers (SSE/AVX)
	case X64Register::XMM0:
		return 154;	// CV_AMD64_XMM0
	case X64Register::XMM1:
		return 155;	// CV_AMD64_XMM1
	case X64Register::XMM2:
		return 156;	// CV_AMD64_XMM2
	case X64Register::XMM3:
		return 157;	// CV_AMD64_XMM3
	case X64Register::XMM4:
		return 158;	// CV_AMD64_XMM4
	case X64Register::XMM5:
		return 159;	// CV_AMD64_XMM5
	case X64Register::XMM6:
		return 160;	// CV_AMD64_XMM6
	case X64Register::XMM7:
		return 161;	// CV_AMD64_XMM7
	case X64Register::XMM8:
		return 162;	// CV_AMD64_XMM8
	case X64Register::XMM9:
		return 163;	// CV_AMD64_XMM9
	case X64Register::XMM10:
		return 164; // CV_AMD64_XMM10
	case X64Register::XMM11:
		return 165; // CV_AMD64_XMM11
	case X64Register::XMM12:
		return 166; // CV_AMD64_XMM12
	case X64Register::XMM13:
		return 167; // CV_AMD64_XMM13
	case X64Register::XMM14:
		return 168; // CV_AMD64_XMM14
	case X64Register::XMM15:
		return 169; // CV_AMD64_XMM15
	default:
		throw InternalError("Unsupported X64Register");
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::resetFunctionState() {
	next_temp_var_offset_ = 8;
	current_function_frame_align_ = 16;
	current_function_home_region_bytes_ = 0;
	current_function_realigns_rbp_ = false;
	funclet_keeps_unaligned_rbp_ = false;
	realign_epilogue_add_rsp_patches_.clear();
	canonical_frame_top_lea_patches_.clear();
	seh_funclet_lea_rbp_patches_.clear();
	canonical_top_frame_offsets_.clear();
	current_function_reserved_catch_ref_temp_size_ = 0;
	current_function_reserved_catch_ref_temps_.clear();
	current_function_reserved_catch_obj_padding_size_ = 0;
	current_function_reserved_catch_return_slot_size_ = 0;
	current_function_try_blocks_.clear();
	current_try_block_ = nullptr;
	try_block_nesting_stack_.clear();
	pending_catch_try_index_ = SIZE_MAX;
	current_catch_handler_ = nullptr;
	current_catch_handler_ref_ = ActiveCatchHandlerRef{};
	current_function_local_objects_.clear();
	construction_flag_offsets_.clear();
	current_function_unwind_map_.clear();
	current_exception_state_ = -1;
	current_function_seh_try_blocks_.clear();
	seh_try_block_stack_.clear();
	current_seh_filter_funclet_offset_ = 0;
	catch_codegen_context_stack_.clear();
	in_catch_funclet_ = false;
	catch_funclet_return_slot_offset_ = 0;
	catch_funclet_return_flag_slot_offset_ = 0;
	catch_funclet_return_label_counter_ = 0;
	catch_has_pending_parent_return_ = false;
	current_function_return_type_index_ = nativeTypeIndex(TypeCategory::Void);
	current_function_return_size_in_bits_ = 0;
	current_catch_continuation_label_ = StringHandle();
	catch_return_bridges_.clear();
	catch_continuation_fixup_map_.clear();
	catch_continuation_sub_rsp_patches_.clear();
	catch_continuation_lea_rbp_patches_.clear();
	eh_prologue_lea_rbp_offset_ = 0;
	eh_prologue_extra_sub_rsp_offset_ = 0;
	catch_funclet_lea_rbp_patches_.clear();
	cleanup_funclet_lea_rbp_patches_.clear();
	pending_windows_function_cleanup_vars_.clear();
	loop_context_stack_.clear();
	inside_catch_handler_ = false;
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
		current_function_cfi_.clear();
		current_function_cleanup_lp_offset_ = 0;
		current_function_is_noexcept_ = false;
		elf_no_match_lp_label_ = StringHandle();
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::flushPendingGlobalRelocationsForCurrentFunction(uint32_t function_start, uint32_t function_length) {
	const uint64_t function_end = static_cast<uint64_t>(function_start) + function_length;
	std::vector<PendingGlobalRelocation> remaining;
	remaining.reserve(pending_global_relocations_.size());
	for (const PendingGlobalRelocation& reloc : pending_global_relocations_) {
		if (reloc.offset >= function_start && reloc.offset < function_end) {
			writer.add_text_relocation(reloc.offset, std::string(StringTable::getStringView(reloc.symbol_name)), reloc.type, reloc.addend);
		} else {
			remaining.push_back(reloc);
		}
	}
	pending_global_relocations_ = std::move(remaining);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitCurrentFunctionUnwind(uint32_t function_length, uint32_t total_stack) {
	auto [try_blocks, unwind_map] = convertExceptionInfoToWriterFormat();
	auto seh_try_blocks = convertSehInfoToWriterFormat();

	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
		patchElfCatchFilterValues(try_blocks);
		std::vector<ElfFileWriter::CleanupBlockInfo> cleanup_blocks;
		if (current_function_cleanup_lp_offset_ > 0) {
			cleanup_blocks.push_back({0, current_function_cleanup_lp_offset_, current_function_cleanup_lp_offset_});
		}
		writer.add_function_exception_info(StringTable::getStringView(current_function_mangled_name_), current_function_offset_, function_length, try_blocks, unwind_map, current_function_cfi_, cleanup_blocks);
		elf_catch_filter_patches_.clear();
	} else if (current_function_has_vague_linkage_comdat_) {
		flushPendingGlobalRelocationsForCurrentFunction(current_function_offset_, function_length);
		std::span<const uint8_t> text_bytes(textSectionData.data() + current_function_offset_, function_length);
		writer.emitNativeVagueLinkageFunction(StringTable::getStringView(current_function_mangled_name_), text_bytes);
		writer.add_function_exception_info(StringTable::getStringView(current_function_mangled_name_), 0, function_length, try_blocks, unwind_map, seh_try_blocks, total_stack, kWindowsStackProbePrefixSize, current_function_realigns_rbp_);
		writer.finishNativeComdatFunction();
		textSectionData.resize(current_function_offset_);
	} else {
		writer.add_function_exception_info(StringTable::getStringView(current_function_mangled_name_), current_function_offset_, function_length, try_blocks, unwind_map, seh_try_blocks, total_stack, kWindowsStackProbePrefixSize, current_function_realigns_rbp_);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::injectNoexceptTerminateLPIfNeeded() {
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
		if (g_enable_exceptions && current_function_is_noexcept_ && current_function_cleanup_lp_offset_ == 0) {
			current_function_cleanup_lp_offset_ =
				static_cast<uint32_t>(textSectionData.size()) - current_function_offset_;
				// Exception pointer arrives in RAX (Itanium ABI landing-pad calling convention).
				// Move it to RDI (first SysV integer argument) then call __cxa_call_terminate.
			emitMovRegReg(X64Register::RDI, X64Register::RAX);
			emitCall("__cxa_call_terminate");
		}
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleFunctionDecl(const IrInstruction& instruction) {
	assert(instruction.hasTypedPayload() && "FunctionDecl instruction must use typed payload");

		// Reset register allocator state for the new function
		// This ensures registers from previous functions don't interfere
	regAlloc.reset();

		// Use typed payload path
	const auto& func_decl = instruction.getTypedPayload<FunctionDeclOp>();
	if (func_decl.lifecycle == IrFunctionLifecycle::CodegenSyntheticTrivialConstructor) {
		const bool has_only_abi_parameter = func_decl.returns_this && func_decl.parameters.size() == 1 &&
			func_decl.parameters.front().name == StringTable::getOrInternStringHandle(kMsvcMostDerivedConstructorParameter);
		if ((!func_decl.parameters.empty() && !has_only_abi_parameter) || !func_decl.is_inline || !func_decl.struct_name.isValid()) {
			throw InternalError("Malformed codegen-synthetic trivial constructor FunctionDecl");
		}
	} else if (func_decl.lifecycle == IrFunctionLifecycle::CodegenSyntheticDestructor) {
		if (!func_decl.parameters.empty() || !func_decl.is_inline || !func_decl.struct_name.isValid()) {
			throw InternalError("Malformed codegen-synthetic destructor FunctionDecl");
		}
	} else if (func_decl.lifecycle == IrFunctionLifecycle::CodegenSyntheticDeletingDestructor) {
		if (func_decl.parameters.size() != 1 || func_decl.parameters.front().size_in_bits.value != 32 || !func_decl.struct_name.isValid()) {
			throw InternalError("Malformed codegen-synthetic deleting destructor FunctionDecl");
		}
	}

		// Use mangled name if available (for member functions like lambda operator()),
		// otherwise use function_name. This is important for nested lambdas where multiple
		// operator() functions would otherwise have the same name.
		// Phase 4: Use helpers
	StringHandle mangled_handle = func_decl.getMangledName();
	StringHandle func_name_handle = func_decl.getFunctionName();
	StringHandle struct_name_handle = func_decl.getStructName();
	std::string_view mangled = StringTable::getStringView(mangled_handle);
	std::string_view func_name = mangled_handle.handle != 0 ? mangled : StringTable::getStringView(func_name_handle);
	std::string_view struct_name = StringTable::getStringView(struct_name_handle);

		// Construct return type
	TypeSpecifierNode return_type(func_decl.return_type_index, func_decl.return_size_in_bits,
		Token{}, CVQualifier::None, ReferenceQualifier::None);
	for (int i = 0; i < func_decl.return_pointer_depth.value; ++i) {
		return_type.add_pointer_level();
	}

		// Extract parameters
	std::vector<TypeSpecifierNode> parameter_types;
	for (const auto& param : func_decl.parameters) {
		TypeSpecifierNode param_type(param.type_index, param.size_in_bits,
			Token{}, param.cv_qualifier, param.ref_qualifier);
		for (int i = 0; i < param.pointer_depth.value; ++i) {
			param_type.add_pointer_level();
		}
		parameter_types.push_back(param_type);
	}

	Linkage linkage = func_decl.linkage;
	bool is_variadic = func_decl.is_variadic;
	std::string_view mangled_name = StringTable::getStringView(func_decl.getMangledName());	// Phase 4: Use helper

		// Add function signature to the object file writer (still needed for debug info)
		// but use the pre-computed mangled name instead of regenerating it
	bool is_inline = func_decl.is_inline;
	// SELECT_ANY COMDAT follows C++ vague linkage, not "is a member function".
	const bool has_vague_linkage_comdat = is_inline && linkage != Linkage::C;
	if (!struct_name.empty()) {
			// Member function - include struct name
		writer.addFunctionSignature(func_name, return_type, parameter_types, struct_name, linkage, is_variadic, mangled_name, is_inline);
	} else {
			// Regular function
		writer.addFunctionSignature(func_name, return_type, parameter_types, linkage, is_variadic, mangled_name, is_inline);
	}

		// Finalize previous function before starting new one
	if (current_function_name_.isValid()) {
				// Branch fixups and local labels are function-scoped. Patch and clear them now
				// before finalizing the previous function so later functions cannot reuse or
				// overwrite label state from this one.
		finalizeFunctionBranches();

			// Calculate actual stack space needed from scope_stack_space (which includes varargs area if present)
			// scope_stack_space is negative (offset from RBP), so negate to get positive size
		size_t total_stack = static_cast<size_t>(-variable_scopes.back().scope_stack_space);

			// Ensure stack frame also covers any catch object slot used by FH3 materialization.
			// Some catch temp offsets are reserved through EH paths and may not be reflected in
			// scope_stack_space at this point.
		for (const auto& try_block : current_function_try_blocks_) {
			for (const auto& handler : try_block.catch_handlers) {
				if (handler.catch_obj_stack_offset < 0) {
					size_t required_stack = static_cast<size_t>(-handler.catch_obj_stack_offset);
					if (required_stack > total_stack) {
						total_stack = required_stack;
					}
				}
			}
		}

			// For C++ EH functions with the establisher-frame model (FrameOffset>0),
			// ensure 32 bytes of shadow/home space at the bottom of the frame.
			// The CRT's exception processing may clobber the first 32 bytes of the
			// establisher frame (shadow space for callee use), so all meaningful
			// variables must be allocated above that region.
		if (current_function_has_cpp_eh_) {
			size_t vars_used = static_cast<size_t>(-variable_scopes.back().scope_stack_space);
			if (total_stack < vars_used + 32) {
				total_stack = vars_used + 32;
			}
		}

			// Align stack so that after `push rbp; sub rsp, total_stack` the stack is 16-byte aligned
			// System V AMD64 / MS x64: after `push rbp`, RSP is misaligned by 8 bytes.
			// Subtracting a 16-byte-aligned stack size keeps RSP % 16 == 8 at call sites,
			// so align total_stack up to the next 16-byte boundary.
		if (total_stack % 16 != 0) {
			total_stack = (total_stack + 15) & ~static_cast<size_t>(15);
		}

		checkedStackFrameSize(total_stack);
		patchWindowsStackProbe(static_cast<uint32_t>(total_stack));

		emitWindowsCleanupFuncletsAndPopulateUnwindMap();

				// Windows EH (MSVC ABI): the establisher-frame size is capped at 15*16=240 bytes
				// (maximum SET_FPREG offset encodable in unwind codes).  Anything above that goes
				// into a second SUB RSP patched via eh_prologue_extra_sub_rsp_offset_.
				// ELF (SysV ABI): no such cap — the traditional push/mov-rbp/sub-rsp prologue
				// accommodates any frame size in the single SUB RSP, so always use total_stack.
		uint32_t eh_effective_frame_size;
		uint32_t eh_extra_stack_size;
		if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			eh_effective_frame_size = static_cast<uint32_t>(total_stack);
			eh_extra_stack_size = 0;
		} else {
			const bool split_eh_frame = current_function_has_cpp_eh_ && !current_function_realigns_rbp_;
			eh_effective_frame_size = split_eh_frame
										  ? static_cast<uint32_t>(std::min<uint32_t>(static_cast<uint32_t>(total_stack / 16), 15u) * 16)
										  : static_cast<uint32_t>(total_stack);
			eh_extra_stack_size = split_eh_frame ? static_cast<uint32_t>(total_stack) - eh_effective_frame_size : 0;
		}

				// Patch the main prologue SUB RSP immediate.
		if (current_function_prologue_offset_ > 0) {
			uint32_t patch_offset = current_function_prologue_offset_ + 3;
			uint32_t prologue_stack = (current_function_has_cpp_eh_ && !current_function_realigns_rbp_)
										 ? eh_effective_frame_size
										 : static_cast<uint32_t>(total_stack);
			const auto bytes = std::bit_cast<std::array<uint8_t, 4>>(prologue_stack);
			for (int i = 0; i < 4; i++) {
				textSectionData[patch_offset + i] = bytes[i];
			}
		}

				// Patch the optional post-frame SUB RSP in the EH prologue.
		if (eh_prologue_extra_sub_rsp_offset_ > 0) {
			if (eh_extra_stack_size > 0) {
				uint32_t patch_offset = eh_prologue_extra_sub_rsp_offset_ + 3;
				const auto bytes = std::bit_cast<std::array<uint8_t, 4>>(eh_extra_stack_size);
				for (int i = 0; i < 4; i++) {
					textSectionData[patch_offset + i] = bytes[i];
				}
			} else {
				static constexpr std::array<uint8_t, 7> kSevenByteNop = {0x0F, 0x1F, 0x80, 0x00, 0x00, 0x00, 0x00};
				for (size_t i = 0; i < kSevenByteNop.size(); ++i) {
					textSectionData[eh_prologue_extra_sub_rsp_offset_ + i] = kSevenByteNop[i];
				}
			}
		}

		patchCatchContinuationExtraStackToNop();

		for (auto fixup_patch_offset : catch_continuation_lea_rbp_patches_) {
			const auto bytes = std::bit_cast<std::array<char, 4>>(static_cast<uint32_t>(total_stack));
			for (int i = 0; i < 4; i++) {
				textSectionData[fixup_patch_offset + i] = bytes[i];
			}
		}
		catch_continuation_lea_rbp_patches_.clear();

				// Patch C++ EH prologue LEA RBP, [RSP + effective_frame_size]
		if (eh_prologue_lea_rbp_offset_ > 0) {
			uint32_t lea_patch_offset = eh_prologue_lea_rbp_offset_ + 4;
			const auto bytes = std::bit_cast<std::array<char, 4>>(eh_effective_frame_size);
			for (int i = 0; i < 4; i++) {
				textSectionData[lea_patch_offset + i] = bytes[i];
			}
		}

					// Patch catch/cleanup funclet LEA RBP, [RDX + effective_frame_size] instructions.
		uint32_t funclet_parent_rbp_disp = eh_effective_frame_size;
		for (auto funclet_lea_offset : catch_funclet_lea_rbp_patches_) {
			uint32_t lea_patch_offset = funclet_lea_offset + 3;
			const auto bytes = std::bit_cast<std::array<char, 4>>(funclet_parent_rbp_disp);
			for (int i = 0; i < 4; i++) {
				textSectionData[lea_patch_offset + i] = bytes[i];
			}
		}
		catch_funclet_lea_rbp_patches_.clear();

		for (auto funclet_lea_offset : cleanup_funclet_lea_rbp_patches_) {
			uint32_t lea_patch_offset = funclet_lea_offset + 3;
			const auto bytes = std::bit_cast<std::array<char, 4>>(funclet_parent_rbp_disp);
			for (int i = 0; i < 4; i++) {
				textSectionData[lea_patch_offset + i] = bytes[i];
			}
		}
		cleanup_funclet_lea_rbp_patches_.clear();

		for (auto funclet_lea_offset : seh_funclet_lea_rbp_patches_) {
			uint32_t lea_patch_offset = funclet_lea_offset + 3;
			const auto bytes = std::bit_cast<std::array<char, 4>>(static_cast<uint32_t>(total_stack));
			for (int i = 0; i < 4; i++) {
				textSectionData[lea_patch_offset + i] = bytes[i];
			}
		}
		seh_funclet_lea_rbp_patches_.clear();

		for (uint32_t lea_disp_offset : canonical_frame_top_lea_patches_) {
			const auto bytes = std::bit_cast<std::array<char, 4>>(static_cast<uint32_t>(total_stack));
			for (int i = 0; i < 4; i++) {
				textSectionData[lea_disp_offset + i] = bytes[i];
			}
		}
		canonical_frame_top_lea_patches_.clear();

		for (uint32_t add_rsp_offset : realign_epilogue_add_rsp_patches_) {
			const auto bytes = std::bit_cast<std::array<uint8_t, 4>>(static_cast<uint32_t>(total_stack));
			for (int i = 0; i < 4; i++) {
				textSectionData[add_rsp_offset + 3 + i] = bytes[i];
			}
		}
		realign_epilogue_add_rsp_patches_.clear();

			// noexcept enforcement: inject terminate LP if needed (ELF only)
		injectNoexceptTerminateLPIfNeeded();

		uint32_t function_length = static_cast<uint32_t>(textSectionData.size()) - current_function_offset_;

			// Update function length
		const std::string_view finalized_mangled_name = StringTable::getStringView(current_function_mangled_name_);
		writer.update_function_length(finalized_mangled_name, function_length);
		writer.set_function_debug_range(finalized_mangled_name, 0, 0); // doesn't seem needed

		emitCurrentFunctionUnwind(function_length, static_cast<uint32_t>(total_stack));

			// Clean up the previous function's variable scope
			// This happens when we start a NEW function, ensuring the previous function's scope is removed
		if (!variable_scopes.empty()) {
			variable_scopes.pop_back();
		}

			// Reset for new function
		resetFunctionState();
	}

		// align the function to 16 bytes
	static constexpr uint8_t nop = 0x90;
	const uint32_t nop_count = 16 - (textSectionData.size() % 16);
	if (nop_count < 16)
		textSectionData.insert(textSectionData.end(), nop_count, nop);

		// Windows x64 calling convention: Functions must provide home space for parameters
		// Calculate param_count BEFORE calling calculateFunctionStackSpace so it can allocate
		// local variables/temp vars AFTER the parameter home space.
		// SysV AMD64: non-variadic 9-16 byte by-value struct params need TWO register slots each,
		// so count them as 2 to ensure enough param_home_space is reserved.
	size_t param_count = 0;
	{
		for (const auto& p : func_decl.parameters) {
			if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
				if (!is_variadic && is_struct_type(p.paramType()) && p.size_in_bits.value > 0 &&
					!p.pointer_depth.is_pointer() && !p.is_reference()) {
					const SysVAbiValueLayout layout = TargetABI::classifySysVValue(
						p.type_index, p.size_in_bits,
						/*pointer_depth=*/0, /*is_reference=*/false);
					param_count += layout.isMemory() ? 1 : layout.eightbyte_count;
					continue;
				}
			}
			param_count++;
		}
	}
	if (!struct_name.empty() && !func_decl.is_static_member) {
		param_count++;  // Count 'this' pointer for non-static member functions
	}

		// Function debug info is now added in add_function_symbol() with length 0
		// Create std::string where needed for function calls that require it
	std::string func_name_str(func_name);

		// Pop the previous function's scope before creating the new one
		// The finalization code above has already used the previous scope, so it's safe to pop now
	if (!variable_scopes.empty()) {
		variable_scopes.pop_back();
	}

	StackVariableScope& var_scope = variable_scopes.emplace_back();
	// Stack spans are keyed by mangled name because split constructor variants
	// share one unmangled function name but have distinct bodies and flags.
	const std::string stack_span_name = mangled_handle.isValid() ? std::string(mangled) : func_name_str;
	const auto func_stack_space = calculateFunctionStackSpace(stack_span_name, var_scope, param_count);

		// TempVars are now pre-counted in calculateFunctionStackSpace, include them in total
		// Also include outgoing_args_space for function calls made from this function
		// Note: named_vars_size already includes parameter home space, so don't add shadow_stack_space
	uint64_t total_stack_bytes = static_cast<uint64_t>(func_stack_space.named_vars_size) +
		func_stack_space.temp_vars_size + func_stack_space.outgoing_args_space +
		func_stack_space.alignment_slack_bytes;

		// Even if parameters stay in registers, we need space to spill them if needed
		// Member functions have implicit 'this' pointer as first parameter
	if (param_count > 0 && total_stack_bytes < param_count * 8) {
		total_stack_bytes = param_count * 8;
	}

		// Ensure stack alignment to 16 bytes
		// System V AMD64 (Linux): After push rbp, RSP is at 16n. We need RSP at 16m+8 before calls.
		// So total_stack_space should be 16k+8 (rounds up to next 16k+8)
		// Windows x64: Different alignment rules, keep existing 16-byte alignment
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			// Round up to 16k + 8 form for System V AMD64
		total_stack_bytes = ((total_stack_bytes + 7) & ~uint64_t{15}) + 8;
	} else {
			// Round up to 16k form for Windows x64
		total_stack_bytes = (total_stack_bytes + 15) & ~uint64_t{15};
	}
	const uint32_t total_stack_space = checkedStackFrameSize(total_stack_bytes);
	current_function_frame_align_ = std::max<uint32_t>(16, func_stack_space.max_local_alignment);
	current_function_home_region_bytes_ = func_stack_space.home_region_bytes;
	// MSVC-style lea/and RBP on Windows so local slots are absolutely aligned.
	// ELF keeps a fixed RBP (CFA = RBP+16) and uses access-time alignment instead.
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
		current_function_realigns_rbp_ = false;
	} else {
		current_function_realigns_rbp_ = current_function_frame_align_ > 16;
	}
	funclet_keeps_unaligned_rbp_ = false;
	realign_epilogue_add_rsp_patches_.clear();
	canonical_frame_top_lea_patches_.clear();
	seh_funclet_lea_rbp_patches_.clear();
	canonical_top_frame_offsets_.clear();

		// Save function prologue information before setup
	current_function_offset_ = static_cast<uint32_t>(textSectionData.size());
	current_function_name_ = func_name_handle;
	current_function_prologue_offset_ = 0;

	uint32_t func_offset = static_cast<uint32_t>(textSectionData.size());
	writer.add_function_symbol(mangled_name, func_offset, total_stack_space, linkage, has_vague_linkage_comdat);
	current_function_has_vague_linkage_comdat_ = has_vague_linkage_comdat;
	functionSymbols[std::string(func_name)] = func_offset;

		// Track function for debug information
	current_function_name_ = func_name_handle;
	current_function_mangled_name_ = mangled_handle;
	current_function_offset_ = func_offset;
	current_function_is_variadic_ = is_variadic;
	current_function_return_type_index_ = func_decl.return_type_index;
	current_function_return_size_in_bits_ = func_decl.return_size_in_bits.value;
	current_function_has_hidden_return_param_ = func_decl.has_hidden_return_param;  // Track for return statement handling
	current_function_returns_reference_ = func_decl.returns_reference;  // Track if function returns a reference
	current_function_returns_pointer_ = func_decl.return_pointer_depth.value > 0;  // Track if function returns a pointer
	current_function_returns_this_ = func_decl.returns_this;
	current_function_returns_member_pointer_ = func_decl.returns_member_pointer;
	current_function_this_offset_ = 0;
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
		current_function_is_noexcept_ = func_decl.is_noexcept;
	}

		// Set up debug information for this function
		// For now, use file ID 0 (first source file)
	writer.set_current_function_for_debug(std::string(func_name), 0);

		// If this is a member function, check if we need to register vtable for this class
	if (!struct_name.empty()) {
			// Look up the struct type info
		auto struct_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(struct_name));
		if (struct_it != getTypesByNameMap().end()) {
			TypeInfo* type_info = struct_it->second;
			StructTypeInfo* struct_info = type_info->getStructInfo();

			// Mark that this TU is compiling a member function body for this class.
			// This acts as a key-function-like heuristic: only emit a vtable definition
			// when the current TU has actually compiled at least one member function body.
			// For classes whose vtables are provided by the C++ runtime (std::type_info,
			// std::exception, __cxxabiv1::* etc.), no FunctionDecl IR is ever emitted for
			// their member functions, so vtable_defined_in_tu stays false and no vtable
			// definition is emitted — avoiding ODR violations with the runtime library.
			if (struct_info) {
				struct_info->vtable_defined_in_tu = true;
			}

			if (struct_info && struct_info->has_vtable && struct_info->vtable_defined_in_tu) {
					// Use the pre-generated vtable symbol from struct_info
				std::string_view vtable_symbol = struct_info->vtable_symbol;

					// Check if we've already registered this vtable
				bool vtable_exists = false;
				for (const auto& vt : vtables_) {
					if (vt.vtable_symbol == StringTable::getOrInternStringHandle(vtable_symbol)) {
						vtable_exists = true;
						break;
					}
				}

				if (!vtable_exists) {
					const bool use_msvc_thunks = std::is_same_v<TWriterClass, ObjectFileWriter> &&
						NameMangling::g_mangling_style == NameMangling::ManglingStyle::MSVC;
					const bool implicit_virtual_destructor = use_msvc_thunks && NameMangling::hasCoffImplicitVirtualDestructor(*struct_info);
					const std::string_view pure_virtual_symbol = []() {
						if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
							return "__cxa_pure_virtual"sv;
						}
						return "_purecall"sv;
					}();
					auto collectVirtualBaseOffsets = [&](TypeIndex subobject_type_index,
						int64_t offset_to_top) {
						std::vector<int64_t> offsets;
						const StructTypeInfo* source_struct_info = struct_info;
						size_t source_offset = 0;
						if (subobject_type_index.is_valid()) {
							const TypeInfo* source_type_info = tryGetTypeInfo(subobject_type_index);
							source_struct_info = source_type_info ? source_type_info->getStructInfo() : nullptr;
							if (offset_to_top < 0) {
								source_offset = static_cast<size_t>(-offset_to_top);
							}
						}
						if (!source_struct_info || source_struct_info->virtual_bases.empty()) {
							return offsets;
						}
						for (const auto& virtual_base : source_struct_info->virtual_bases) {
							const auto most_derived_virtual_base = std::find_if(
								struct_info->virtual_bases.begin(),
								struct_info->virtual_bases.end(),
								[&](const BaseClassSpecifier& candidate) {
									return candidate.type_index == virtual_base.type_index;
								});
							if (most_derived_virtual_base == struct_info->virtual_bases.end() ||
								most_derived_virtual_base->offset < source_offset) {
								throw InternalError("Vtable registration cannot resolve a virtual-base offset");
							}
							offsets.push_back(static_cast<int64_t>(most_derived_virtual_base->offset - source_offset));
						}
						return offsets;
					};
					auto getVirtualFunctionSymbol = [&](const StructMemberFunction* vfunc) -> std::string {
						if (!vfunc) {
							return {};
						}
						if (vfunc->is_destructor && implicit_virtual_destructor) {
							return buildDestructorMangledNameFromString(struct_name, NameMangling::DestructorVariant::VectorDeleting);
						}
						if (vfunc->is_pure_virtual) {
							return std::string(pure_virtual_symbol);
						}
						if (vfunc->is_destructor) {
							const auto& dtor_node = vfunc->function_decl.as<DestructorDeclarationNode>();
							if constexpr (std::is_same_v<TWriterClass, ObjectFileWriter>) {
								if (NameMangling::g_mangling_style == NameMangling::ManglingStyle::MSVC) {
									return buildDestructorMangledNameFromString(dtor_node.struct_name().view(), NameMangling::DestructorVariant::VectorDeleting);
								}
							}
							return std::string(NameMangling::generateMangledNameFromNode(dtor_node).view());
						}

						const auto& func_node = vfunc->function_decl.as<FunctionDeclarationNode>();
						if (use_msvc_thunks) {
							return std::string(func_node.has_mangled_name() ? func_node.mangled_name() :
								NameMangling::generateMangledNameFromNode(func_node, func_node.namespace_handle()).view());
						}
						std::vector<std::string_view> empty_ns_path;
						return std::string(NameMangling::generateMangledName(
							StringTable::getStringView(vfunc->getName()),
							func_node.decl_node().type_specifier_node(),
							func_node.parameter_nodes(),
							false,
							StringTable::getOrInternStringHandle(func_node.parent_struct_name()),
							empty_ns_path,
							Linkage::CPlusPlus,
							func_node.is_const_member_function()).view());
					};

						// Register this vtable - we'll populate function symbols as we encounter them
						VTableInfo vtable_info;
						vtable_info.vtable_symbol = StringTable::getOrInternStringHandle(vtable_symbol);
						vtable_info.class_name = StringTable::getOrInternStringHandle(struct_name);
						vtable_info.virtual_base_offsets = collectVirtualBaseOffsets({}, 0);

						// Reserve space for vtable entries
					vtable_info.function_symbols.resize(struct_info->vtable.size());

						// Initialize vtable entries with appropriate function symbols:
						// - Pure virtual functions: __cxa_pure_virtual / _purecall
						// - Inherited functions (from base classes): base class's mangled function name
						// - Overridden functions: will be updated when we process the derived class's function definition
					for (size_t i = 0; const auto* vfunc : struct_info->vtable) {
						if (vfunc) {
							vtable_info.function_symbols[i] = getVirtualFunctionSymbol(vfunc);
						}
						++i;
					}

						// Populate RTTI base descriptors recursively so dynamic_cast can
						// see transitive bases such as Base inside MoreDerived -> Derived -> Base.
					auto countReachableBases = [&](const auto& self, const StructTypeInfo* current_struct) -> uint32_t {
						if (!current_struct) {
							return 0;
						}
						uint32_t count = 0;
						for (const auto& base : current_struct->base_classes) {
							++count;
							if (const TypeInfo* base_ti = tryGetTypeInfo(base.type_index)) {
								count += self(self, base_ti->getStructInfo());
							}
						}
						return count;
					};
					auto appendBaseClassInfo = [&](const auto& self, const StructTypeInfo* current_struct, uint32_t accumulated_offset) -> void {
						if (!current_struct) {
							return;
						}
						for (const auto& base : current_struct->base_classes) {
							if (const TypeInfo* base_ti = tryGetTypeInfo(base.type_index)) {
								const TypeInfo& base_type = *base_ti;
								if (!base_type.isStruct()) {
									continue;
								}
								const StructTypeInfo* base_struct = base_type.getStructInfo();
								if (!base_struct) {
									continue;
								}
								uint32_t base_offset = accumulated_offset + static_cast<uint32_t>(base.offset);
								vtable_info.base_class_names.push_back(std::string(StringTable::getStringView(base_struct->getName())));

								ObjectFileWriter::BaseClassDescriptorInfo bci;
								bci.name = std::string(StringTable::getStringView(base_struct->getName()));
								bci.num_contained_bases = countReachableBases(countReachableBases, base_struct);
								bci.offset = base_offset;
								bci.is_virtual = base.is_virtual;
								vtable_info.base_class_info.push_back(bci);

								self(self, base_struct, base_offset);
							}
						}
					};
					appendBaseClassInfo(appendBaseClassInfo, struct_info, 0);

						// Add RTTI information for this class
					vtable_info.rtti_info = struct_info->rtti_info;

					auto registerSecondaryVTable = [&](const BaseClassSpecifier& base) {
						if (base.offset == 0) {
							return;
						}
						const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index);
						const StructTypeInfo* base_struct_info = base_type_info ? base_type_info->getStructInfo() : nullptr;
						if (!base_struct_info || !base_struct_info->has_vtable) {
							return;
						}

						StringHandle secondary_vtable_symbol = NameMangling::generateSecondaryVTableSymbol(
							struct_name,
							StringTable::getStringView(base_type_info->name()),
							base.offset);
						for (const auto& vt : vtables_) {
							if (vt.vtable_symbol == secondary_vtable_symbol) {
								return;
							}
						}

						VTableInfo secondary_vtable_info;
						secondary_vtable_info.vtable_symbol = secondary_vtable_symbol;
						secondary_vtable_info.class_name = StringTable::getOrInternStringHandle(struct_name);
						secondary_vtable_info.subobject_type_index = base.type_index;
						secondary_vtable_info.offset_to_top = -static_cast<int64_t>(base.offset);
						secondary_vtable_info.virtual_base_offsets =
							collectVirtualBaseOffsets(base.type_index, secondary_vtable_info.offset_to_top);
						secondary_vtable_info.function_symbols.resize(base_struct_info->vtable.size());
						for (size_t i = 0; i < base_struct_info->vtable.size(); ++i) {
							const StructMemberFunction* vfunc = base_struct_info->vtable[i];
							const StructMemberFunction* selected_vfunc = vfunc;
							int64_t adjustment = 0;
							if (use_msvc_thunks && vfunc && vfunc->is_destructor) {
								if (const auto* destructor = struct_info->findDestructor()) {
									selected_vfunc = destructor;
								}
								adjustment = static_cast<int64_t>(base.offset);
							} else if (use_msvc_thunks && vfunc) {
								const CoffSecondaryTarget target = selectCoffSecondaryTarget(*struct_info, base, *vfunc);
								selected_vfunc = target.member;
								adjustment = target.adjustment;
							} else if (vfunc && !vfunc->is_destructor) {
								for (const auto& candidate : struct_info->member_functions) {
									if ((candidate.is_virtual || candidate.is_override) &&
										candidate.getName() == vfunc->getName()) {
										selected_vfunc = &candidate;
										break;
									}
								}
							}
							auto& symbol = secondary_vtable_info.function_symbols[i];
							symbol = getVirtualFunctionSymbol(selected_vfunc);
							if (adjustment != 0 && (!selected_vfunc->is_pure_virtual || (selected_vfunc->is_destructor && implicit_virtual_destructor))) {
								const auto* const function = selected_vfunc->function_decl.get_if<FunctionDeclarationNode>();
								NameMangling::MangledName thunk;
								if (!base.is_virtual) {
									thunk = function != nullptr ? NameMangling::generateMsvcVirtualThunkName(*type_info, *selected_vfunc, adjustment) :
										NameMangling::generateMsvcDeletingThunkName(secondary_vtable_info.class_name, adjustment);
								}
								if (thunk.empty()) {
									// The vtable describes one complete layout. Its adjustment does not use a native vtordisp field.
									thunk = NameMangling::MangledName(StringBuilder().append("__flashcpp_vtable_adjust_").append(secondary_vtable_symbol)
										.append('_').append(i).commit());
								}
								const bool has_return_slot = function != nullptr && needsHiddenReturnParam(function->decl_node().type_specifier_node(), true);
								this_adjusting_thunks_.push_back({thunk, StringTable::getOrInternStringHandle(symbol), adjustment,
									has_return_slot ? X64Register::RDX : X64Register::RCX});
								symbol = thunk.view();
							}
						}
						secondary_vtable_info.base_class_names = vtable_info.base_class_names;
						secondary_vtable_info.base_class_info = vtable_info.base_class_info;
						secondary_vtable_info.rtti_info = struct_info->rtti_info;
						vtables_.push_back(std::move(secondary_vtable_info));
					};

					vtables_.push_back(vtable_info);
				struct PendingSecondaryBase {
					BaseClassSpecifier specifier;
					const StructTypeInfo* owner = nullptr;
				};
				std::vector<PendingSecondaryBase> pending_bases;
				std::vector<std::pair<TypeIndex, size_t>> visited_bases;
				auto resolvePendingOwner = [&](TypeIndex type_index) {
					const TypeInfo* type_info = tryGetTypeInfo(type_index);
					return type_info != nullptr ? type_info->getStructInfo() : nullptr;
				};
				for (const auto& base : struct_info->base_classes) {
					pending_bases.push_back({base, resolvePendingOwner(base.type_index)});
				}
				for (const auto& virtual_base : struct_info->virtual_bases) {
					pending_bases.push_back({virtual_base, resolvePendingOwner(virtual_base.type_index)});
				}
				while (!pending_bases.empty()) {
					PendingSecondaryBase current = std::move(pending_bases.back());
					pending_bases.pop_back();
					const bool visited = std::ranges::any_of(visited_bases, [&](const auto& entry) {
						return entry.first == current.specifier.type_index && entry.second == current.specifier.offset;
					});
					if (visited) {
						continue;
					}
					visited_bases.push_back({current.specifier.type_index, current.specifier.offset});
					registerSecondaryVTable(current.specifier);
					if (current.owner == nullptr) {
						continue;
					}
					for (const auto& child : current.owner->base_classes) {
						if (child.is_virtual || child.is_deferred) {
							continue;
						}
						const TypeInfo* child_type_info = tryGetTypeInfo(child.type_index);
						const StructTypeInfo* child_struct_info = child_type_info ? child_type_info->getStructInfo() : nullptr;
						if (child_struct_info == nullptr) {
							continue;
						}
						BaseClassSpecifier nested(child);
						nested.offset = current.specifier.offset + child.offset;
						pending_bases.push_back({nested, child_struct_info});
					}
				}
				}

					// Check if this function is virtual and add it to the vtable
				const StructMemberFunction* member_func = nullptr;
					// Use the unmangled function name for lookup (member_functions store unmangled names)
					// Phase 4: Use helper
				StringHandle unmangled_func_name_handle = func_decl.getFunctionName();
				for (const auto& func : struct_info->member_functions) {
					if (func.getName() == unmangled_func_name_handle) {
						member_func = &func;
						break;
					}
				}

				// A destructor slot holds the deleting entry point, not its body.
			const bool is_msvc = NameMangling::g_mangling_style == NameMangling::ManglingStyle::MSVC;
			const bool is_msvc_destructor_slot = member_func != nullptr && member_func->is_destructor && is_msvc;
			if (member_func && member_func->vtable_index >= 0 && !is_msvc_destructor_slot) {
						// Find the vtable entry and update it with the mangled name
					for (auto& vt : vtables_) {
						if (vt.vtable_symbol == vtable_symbol) {
							if (member_func->vtable_index < static_cast<int>(vt.function_symbols.size())) {
								vt.function_symbols[member_func->vtable_index] = mangled_name;
								FLASH_LOG(Codegen, Debug, "  Added virtual function ", func_name,
										  " at vtable index ", member_func->vtable_index);
							}
							break;
						}
					}
				}
			}
		}
	}

		// Add line mapping for function declaration (now that current function is set)
	if (instruction.getLineNumber() > 0) {
			// Also add line mapping for function opening brace (next line)
		addLineMapping(instruction.getLineNumber() + 1);
	}

		// Create a new function scope
	regAlloc.reset();

		// MSVC-style prologue.
		// For C++ EH functions (Windows): push rbp; sub rsp, N; lea rbp, [rsp+N]
		//   This makes establisher_frame = RBP - FrameOffset*16 = RSP_after_prologue,
		//   so _JumpToContinuation restores RSP to the fully-allocated frame level.
		// For non-EH functions: push rbp; mov rbp, rsp; sub rsp, N (traditional style).
		// Always generate prologue - even if total_stack_space is 0, we need RBP for parameter access
	textSectionData.push_back(0x55); // push rbp
	if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
		windows_stack_probe_offset_ = static_cast<uint32_t>(textSectionData.size());
		emitWindowsStackProbePlaceholder(textSectionData);
	}

		// Track CFI: After push rbp, CFA = RSP+16, RBP at CFA-16
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
		current_function_cfi_.push_back({ElfFileWriter::CFIInstruction::PUSH_RBP,
										 static_cast<uint32_t>(textSectionData.size() - current_function_offset_),
										 0});
	}

	bool use_eh_prologue_style = false;
	if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
			// Over-aligned locals use the same lea/and RBP shape MSVC emits so every
			// existing RBP-relative access sees an absolutely aligned frame base.
		use_eh_prologue_style = current_function_has_cpp_eh_ || current_function_realigns_rbp_;
	}

	if (use_eh_prologue_style) {
			// C++ EH / over-aligned prologue:
			//   push rbp
			//   sub rsp, primary
			//   lea rbp, [rsp+primary]
			//   [and rbp, -align] when locals need absolute alignment > 16
			//   sub rsp, extra (EH only when primary is capped)
			// where primary is capped to the max encodable SET_FPREG offset (240 bytes)
			// and extra is any remaining allocation. The final SUB is patched to a 7-byte
			// NOP block when no extra allocation is needed.

			// SUB RSP, imm32 (7 bytes) for the establisher-frame allocation.
		current_function_prologue_offset_ = static_cast<uint32_t>(textSectionData.size());
		textSectionData.push_back(0x48); // REX.W
		textSectionData.push_back(0x81); // SUB with 32-bit immediate
		textSectionData.push_back(0xEC); // RSP
		textSectionData.push_back(0x00);
		textSectionData.push_back(0x00);
		textSectionData.push_back(0x00);
		textSectionData.push_back(0x00);

			// LEA RBP, [RSP + imm32] (8 bytes) - placeholder, patched at function end
			// Encoding: 48 8D AC 24 XX XX XX XX (REX.W LEA RBP, [RSP+disp32])
		eh_prologue_lea_rbp_offset_ = static_cast<uint32_t>(textSectionData.size());
		textSectionData.push_back(0x48); // REX.W
		textSectionData.push_back(0x8D); // LEA
		textSectionData.push_back(0xAC); // ModR/M: RBP, [SIB+disp32]
		textSectionData.push_back(0x24); // SIB: base=RSP, index=none
		textSectionData.push_back(0x00); // disp32 placeholder
		textSectionData.push_back(0x00);
		textSectionData.push_back(0x00);
		textSectionData.push_back(0x00);

			// Optional extra SUB RSP, imm32 (7 bytes) after SET_FPREG.
			// Patched to either SUB RSP, extra or a 7-byte NOP sequence at function end.
			// Over-aligned frames allocate everything in the primary SUB (RSP-based unwind).
		eh_prologue_extra_sub_rsp_offset_ = 0;
		if (current_function_has_cpp_eh_ && !current_function_realigns_rbp_) {
			eh_prologue_extra_sub_rsp_offset_ = static_cast<uint32_t>(textSectionData.size());
			textSectionData.push_back(0x48); // REX.W
			textSectionData.push_back(0x81); // SUB with 32-bit immediate
			textSectionData.push_back(0xEC); // RSP
			textSectionData.push_back(0x00);
			textSectionData.push_back(0x00);
			textSectionData.push_back(0x00);
			textSectionData.push_back(0x00);
		}
	} else {
			// Traditional prologue: push rbp(1); mov rbp, rsp(3); sub rsp, N(7)
		textSectionData.push_back(0x48);
		textSectionData.push_back(0x8B);
		textSectionData.push_back(0xEC); // mov rbp, rsp

			// Track CFI: After mov rbp, rsp, CFA = RBP+16
		if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			current_function_cfi_.push_back({ElfFileWriter::CFIInstruction::MOV_RSP_RBP,
											 static_cast<uint32_t>(textSectionData.size() - current_function_offset_),
											 0});
		}

			// SUB RSP, imm32 (7 bytes) - placeholder, patched at function end
		current_function_prologue_offset_ = static_cast<uint32_t>(textSectionData.size());
		textSectionData.push_back(0x48); // REX.W
		textSectionData.push_back(0x81); // SUB with 32-bit immediate
		textSectionData.push_back(0xEC); // RSP
		textSectionData.push_back(0x00);
		textSectionData.push_back(0x00);
		textSectionData.push_back(0x00);
		textSectionData.push_back(0x00);

		eh_prologue_lea_rbp_offset_ = 0; // Not used for non-EH functions
	}

		// For C++ EH functions on Windows, initialize the FH3 unwind help state variable at [rbp-8] to -2.
		// FH3 reads this via dispUnwindHelp; value -2 means "use IP-to-state map" for lookup.
		// For over-aligned frames this must happen BEFORE `and rbp` so the state stays at
		// EstablisherFrame(=RSP)+N-8 while locals use the aligned RBP.
	if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
		if (current_function_has_cpp_eh_) {
				// mov qword [rbp-8], -2  (8 bytes: 48 C7 45 F8 FE FF FF FF)
			textSectionData.push_back(0x48); // REX.W
			textSectionData.push_back(0xC7); // MOV r/m64, imm32
			textSectionData.push_back(0x45); // [rbp + disp8]
			textSectionData.push_back(0xF8); // disp8 = -8
			textSectionData.push_back(0xFE); // imm32 = 0xFFFFFFFE = -2
			textSectionData.push_back(0xFF);
			textSectionData.push_back(0xFF);
			textSectionData.push_back(0xFF);
		}
	}

	if (current_function_realigns_rbp_) {
			// and rbp, -align after EH state / before param spills and locals
		emitAndImm64(X64Register::RBP, static_cast<uint64_t>(0) - static_cast<uint64_t>(current_function_frame_align_));
	}

		// For RBP-relative addressing, we start with negative offset after total allocated space
	if (variable_scopes.empty()) {
		FLASH_LOG(Codegen, Error, "FATAL: variable_scopes is EMPTY!");
		std::abort();
	}
		// Set scope_stack_space to include ALL pre-allocated space (named + shadow + temp_vars)
		// TempVars are allocated within this space, not extending beyond it
	variable_scopes.back().scope_stack_space = -total_stack_space;

		// Store named_vars size for TempVar offset calculation
		// Note: named_vars_size already includes parameter home space
		// IMPORTANT: Don't include outgoing_args_space here - TempVars go AFTER named vars but BEFORE outgoing args
	current_function_named_vars_size_ = func_stack_space.named_vars_size;
	next_temp_var_offset_ = 8 + static_cast<int>(current_function_reserved_catch_obj_padding_size_ + current_function_reserved_catch_return_slot_size_);

	construction_flag_offsets_.clear();
	for (LocalVarId local_id : pending_construction_locals_) {
		next_temp_var_offset_ += 8;
		const int32_t flag_offset = -(static_cast<int32_t>(current_function_named_vars_size_) + next_temp_var_offset_);
		construction_flag_offsets_[local_id.value] = flag_offset;
		emitMovDwordImmToFrame(flag_offset, 0);
	}
	pending_construction_locals_.clear();

	if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
		if (!current_function_reserved_catch_ref_temps_.empty()) {
			const uint32_t base_named_vars_size = current_function_named_vars_size_ - current_function_reserved_catch_ref_temp_size_ - current_function_reserved_catch_obj_padding_size_ - current_function_reserved_catch_return_slot_size_;
			uint32_t reserved_offset = 8;
			for (size_t temp_number : current_function_reserved_catch_ref_temps_) {
				int32_t offset = -(static_cast<int32_t>(base_named_vars_size) + static_cast<int32_t>(reserved_offset));
				auto& temp_info = temporarySlot(TempVar{temp_number});
				temp_info.offset = offset;
				temp_info.size_bits = 64;
				reserved_offset += 8;
			}
		}
	}

			// Handle parameters
	const int coff_eh_param_home_bias = (!std::is_same_v<TWriterClass, ElfFileWriter> && current_function_has_cpp_eh_) ? 1 : 0;
	struct ParameterInfo {
		TypeIndex type_index;
		TypeCategory param_type;
		int param_size;
		std::string_view param_name;
		int paramNumber;
		int offset;
		X64Register src_reg;
		int pointer_depth;
		bool is_reference;
		std::optional<SysVAbiValueLayout> sysv_aggregate_layout;
		std::array<X64Register, 2> aggregate_registers{X64Register::Count, X64Register::Count};
	};
	std::vector<ParameterInfo> parameters;

			// For member functions, add implicit 'this' pointer as first parameter
	int param_offset_adjustment = 0;

			// For functions returning struct by value, add hidden return parameter FIRST
			// This comes BEFORE all other parameters (including 'this' for member functions)
			// System V AMD64: hidden param in RDI (first register)
			// Windows x64: hidden param in RCX (first register)
	if (func_decl.has_hidden_return_param) {
		int return_slot_offset = -(coff_eh_param_home_bias + 1) * 8;
		if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
			if (is_variadic) {
				return_slot_offset = getWin64CalleeArgumentHomeOffset(0);
			}
		}
		variable_scopes.back().variables[StringTable::getOrInternStringHandle("__return_slot")].offset = return_slot_offset;

		X64Register return_slot_reg = getIntParamReg<TWriterClass>(0);  // Always first register
		parameters.push_back({nativeTypeIndex(TypeCategory::Struct), TypeCategory::Struct, 64, "__return_slot", 0,
			return_slot_offset, return_slot_reg, 1, false, std::nullopt,
			{X64Register::Count, X64Register::Count}});
		regAlloc.allocateSpecific(return_slot_reg, return_slot_offset);

		param_offset_adjustment = 1;	 // Shift other parameters (including 'this') by 1

		FLASH_LOG_FORMAT(Codegen, Debug,
						 "Function {} has hidden return parameter at offset {} in register {}",
						 func_name, return_slot_offset, static_cast<int>(return_slot_reg));
	}

			// For non-static member functions, add 'this' pointer parameter
			// This comes after hidden return parameter (if present)
			// Static member functions have no 'this' pointer
	int this_offset_saved = 0;  // Will be set if this is a member function
	if (!struct_name.empty() && !func_decl.is_static_member) {
		int this_offset = (param_offset_adjustment + coff_eh_param_home_bias + 1) * -8;
		if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
			if (is_variadic) {
				this_offset = getWin64CalleeArgumentHomeOffset(
					static_cast<size_t>(param_offset_adjustment));
			}
		}
		this_offset_saved = this_offset;	 // Save for later indirect_stack_info_ registration
		current_function_this_offset_ = this_offset;
		variable_scopes.back().variables[StringTable::getOrInternStringHandle("this")].offset = this_offset;

			// Add 'this' parameter to debug information
		writer.add_function_parameter("this", 0x603, this_offset);  // 0x603 = T_64PVOID (pointer type)

			// Store 'this' parameter info (register depends on param_offset_adjustment)
		X64Register this_reg = getIntParamReg<TWriterClass>(param_offset_adjustment);
		parameters.push_back({nativeTypeIndex(TypeCategory::Struct), TypeCategory::Struct, 64, "this", param_offset_adjustment,
			this_offset, this_reg, 1, false, std::nullopt,
			{X64Register::Count, X64Register::Count}});
		regAlloc.allocateSpecific(this_reg, this_offset);

		param_offset_adjustment++;  // Shift regular parameters by 1 more
	}

		// Use separate counters for integer and float parameter registers (System V AMD64 ABI)
		// For member functions, 'this' was already added above and consumed index 0,
		// so we start counting from param_offset_adjustment (which is 1 for member functions)
		// These counters are used to compute gp_offset/fp_offset for variadic functions
	size_t int_param_reg_index = param_offset_adjustment;
	size_t float_param_reg_index = 0;

		// param_slot_index tracks the "effective slot number" used for offset calculation.
		// For non-variadic SysV 9-16 byte by-value struct params, it advances by 2 (two register slots);
		// for all other params it advances by 1.  This ensures their frame offsets don't collide.
	int param_slot_index = static_cast<int>(param_offset_adjustment);
		// stack_param_index counts how many parameter slots have overflowed to the stack so far,
		// regardless of type (float vs int).  On SysV AMD64, float and int register banks are
		// independent, so both can overflow at the same time — using a single unified counter
		// ensures callee stack-param offsets match the caller's stack_arg_count-based layout.
	size_t stack_param_index = 0;

		// First pass: collect all parameter information
	if (!instruction.hasTypedPayload()) {
			// Operand-based path: extract parameters from operands
		size_t paramIndex = FunctionDeclLayout::FIRST_PARAM_INDEX;
			// Clear indirect storage tracking (and stale TempVar reference metadata) from previous function
		clearFunctionTempVarMetadata();

			// Register 'this' as address-only in indirect_stack_info_ (AFTER the clear)
			// This is critical for member function calls that pass 'this' as an argument
			// Without this, the codegen would use LEA (address-of) instead of MOV (load)
			// Set holds_address_only = true because 'this' is a pointer, not a reference -
			// when we return 'this', we should return the pointer value itself, not dereference it
		if (!struct_name.empty() && !func_decl.is_static_member) {
			setAddressOnlyInfo(this_offset_saved, nativeTypeIndex(TypeCategory::Struct), 64, TempVar{0});
		}

		while (paramIndex + FunctionDeclLayout::OPERANDS_PER_PARAM <= instruction.getOperandCount()) {
			auto param_type = instruction.getOperandAs<TypeCategory>(paramIndex + FunctionDeclLayout::PARAM_TYPE);
			auto param_size = instruction.getOperandAs<int>(paramIndex + FunctionDeclLayout::PARAM_SIZE);
			auto param_pointer_depth = instruction.getOperandAs<int>(paramIndex + FunctionDeclLayout::PARAM_POINTER_DEPTH);
				// Fetch is_reference early since it affects register selection (references use integer regs, not float regs)
			bool is_reference = instruction.getOperandAs<bool>(paramIndex + FunctionDeclLayout::PARAM_IS_REFERENCE);

				// Calculate parameter number using FunctionDeclLayout helper
			size_t param_index_in_list = (paramIndex - FunctionDeclLayout::FIRST_PARAM_INDEX) / FunctionDeclLayout::OPERANDS_PER_PARAM;
			int paramNumber = static_cast<int>(param_index_in_list) + param_offset_adjustment;

				// SysV AMD64: non-variadic 9-16 byte by-value structs are passed in two consecutive
				// integer registers and materialized directly in the callee's frame (no pointer indirection).
				// For variadic callees, the register-save-area prologue handles all register args,
				// so this path is gated on !is_variadic.
			if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
				if (is_struct_type(param_type) && param_pointer_depth == 0 && !is_reference) {
					throw InternalError("Legacy FunctionDecl operands lack the TypeIndex required for SysV ABI classification");
				}
			}
			const bool is_two_reg_struct = false;

				// Platform-specific and type-aware offset calculation
			size_t max_int_regs = getMaxIntParamRegs<TWriterClass>();
			size_t max_float_regs = getMaxFloatParamRegs<TWriterClass>();
				// Reference parameters (including rvalue references) are passed as pointers,
				// so they should use integer registers regardless of the underlying type
			bool is_float_param = (param_type == TypeCategory::Float || param_type == TypeCategory::Double) && param_pointer_depth == 0 && !is_reference;

			size_t reg_threshold = is_float_param ? max_float_regs : max_int_regs;
			size_t type_specific_index = is_float_param ? float_param_reg_index : int_param_reg_index;

				// Calculate offset based on whether this parameter comes from a register or stack.
				// Win64 variadic callees use the positional home slots starting at [RBP+16].
				// For SysV two-register structs: struct base = more-negative slot so field_offset-based
				// access (base + field_offset) works correctly:
				//   bytes 0-7 (first reg)  stored at offset       = (param_slot_index+2)*-8
				//   bytes 8-15 (second reg) stored at offset+8    = (param_slot_index+1)*-8
			constexpr bool is_coff_format = !std::is_same_v<TWriterClass, ElfFileWriter>;
			int offset;
			if (is_coff_format) {
				const size_t position = static_cast<size_t>(paramNumber);
				if (is_variadic || position >= WIN64_INT_PARAM_REGS.size()) {
					offset = getWin64CalleeArgumentHomeOffset(position);
				} else {
					offset = -(coff_eh_param_home_bias + paramNumber + 1) * 8;
				}
				param_slot_index++;
			} else if (type_specific_index + (is_two_reg_struct ? 2 : 1) <= reg_threshold) {
					// Parameter comes from register - allocate home/shadow space.
					// Use param_slot_index so two-register struct params don't collide with neighbours.
					// For two-register structs, both slots must fit; otherwise fall through to stack path.
				if (is_two_reg_struct) {
					offset = (param_slot_index + coff_eh_param_home_bias + 2) * -8;	// struct base at more-negative slot
					param_slot_index += 2;
				} else {
					offset = (param_slot_index + coff_eh_param_home_bias + 1) * -8;
					param_slot_index++;
				}
			} else {
					// Parameter comes from stack - calculate positive offset
					// Stack parameters start at [rbp+16] (after return address at [rbp+8] and saved rbp at [rbp+0])
					// Stack params start after: saved rbp [+0], return addr [+8], shadow space (32 on Win64, 0 on SysV)
					// Use stack_param_index (not type_specific_index - reg_threshold) so that mixed
					// float and int stack params get consecutive slots matching the caller's layout.
				offset = 16 + static_cast<int>(getShadowSpaceSize<TWriterClass>()) + static_cast<int>(stack_param_index) * 8;
				stack_param_index += is_two_reg_struct ? 2 : 1;
				param_slot_index += is_two_reg_struct ? 2 : 1;
			}

			StringHandle param_name_handle = instruction.getOperandAs<StringHandle>(paramIndex + FunctionDeclLayout::PARAM_NAME);
			std::string_view param_name = StringTable::getStringView(param_name_handle);
			variable_scopes.back().variables[param_name_handle].offset = offset;
			variable_scopes.back().variables[param_name_handle].size_in_bits = SizeInBits{static_cast<int>(param_size)};

				// Track reference parameters by their stack offset (they need pointer dereferencing like 'this')
				// Win64 indirect aggregate parameters also have pointer-sized homes.
				// NOTE: Pointer parameters (T*) are NOT tracked here. They hold pointer VALUES directly
				// on the stack, not references. Accessing a pointer param should yield the pointer value;
				// explicit dereference (*ptr) is handled by handleDereference which loads from stack directly.
				// Registering pointers here caused auto-dereferencing in comparisons (e.g., ptr == 0 crashes).
			const bool is_record = param_type == TypeCategory::Struct && param_pointer_depth == 0;
			const bool is_passed_by_reference = recordParameterIsPassedIndirectly(is_reference, is_record, param_size, is_coff_format);
			if (is_passed_by_reference) {
				setReferenceInfo(offset, TypeIndex{0, param_type}, param_size,
								 instruction.getOperandAs<bool>(paramIndex + FunctionDeclLayout::PARAM_IS_RVALUE_REFERENCE), TempVar{0});
			}

				// Add parameter to debug information
			uint32_t param_type_index = 0x74; // T_INT4 for int parameters
			if (param_pointer_depth > 0) {
				param_type_index = 0x603;  // T_64PVOID for pointer types
			} else {
				param_type_index = codeViewTypeIndex(param_type);
			}
			writer.add_function_parameter(std::string(param_name), param_type_index, offset);

			bool use_register = false;
			X64Register src_reg = X64Register::Count;
			X64Register second_reg = X64Register::Count;
			if (is_coff_format) {
				const size_t position = static_cast<size_t>(paramNumber);
				if (position < WIN64_INT_PARAM_REGS.size()) {
					const Win64ScalarArgumentClass argument_class =
						is_float_param ? Win64ScalarArgumentClass::FloatingPoint
									   : Win64ScalarArgumentClass::Integer;
					src_reg = getWin64ScalarArgumentRegister(position, argument_class);
					use_register = true;
				}
			} else if (is_float_param) {
				if (float_param_reg_index < max_float_regs) {
					src_reg = getFloatParamReg<TWriterClass>(float_param_reg_index++);
					use_register = true;
				} else {
					float_param_reg_index++;	 // Still increment counter for stack params
				}
			} else if (is_two_reg_struct) {
					// Two-register struct: consume two consecutive integer registers
				if (int_param_reg_index + 2 <= max_int_regs) {
					src_reg = getIntParamReg<TWriterClass>(int_param_reg_index++);
					second_reg = getIntParamReg<TWriterClass>(int_param_reg_index++);
					use_register = true;
				} else {
					int_param_reg_index += 2;  // Both slots past register file = on stack
				}
			} else {
				if (int_param_reg_index < max_int_regs) {
					src_reg = getIntParamReg<TWriterClass>(int_param_reg_index++);
					use_register = true;
				} else {
					int_param_reg_index++;  // Still increment counter for stack params
				}
			}

			if (use_register) {

					// Don't allocate XMM registers in the general register allocator
				if (!is_float_param) {
					regAlloc.allocateSpecific(src_reg, offset);
						// second_reg holds the upper half of the struct's bytes; it is stored to the
						// frame immediately in the second pass, not tracked as a live register, so
						// it does not need to be registered in regAlloc.
				}

					// Store parameter info for later processing
				parameters.push_back({TypeIndex{0, param_type}, param_type, param_size, param_name, paramNumber,
					offset, src_reg, param_pointer_depth, is_reference, std::nullopt,
					{src_reg, second_reg}});
			}

			paramIndex += FunctionDeclLayout::OPERANDS_PER_PARAM;
		}
	} else {
			// Typed payload path: build ParameterInfo from already-extracted parameter_types
		[[maybe_unused]] const auto& typed_func_decl = instruction.getTypedPayload<FunctionDeclOp>();
			// Clear indirect storage tracking (and stale TempVar reference metadata) from previous function
		clearFunctionTempVarMetadata();

			// Register 'this' as address-only in indirect_stack_info_ (AFTER the clear)
			// This is critical for member function calls that pass 'this' as an argument
			// Without this, the codegen would use LEA (address-of) instead of MOV (load)
			// Set holds_address_only = true because 'this' is a pointer, not a reference -
			// when we return 'this', we should return the pointer value itself, not dereference it
		if (!struct_name.empty() && !func_decl.is_static_member) {
			setAddressOnlyInfo(this_offset_saved, nativeTypeIndex(TypeCategory::Struct), 64, TempVar{0});
		}

			// Reset counters for this code path (they start at param_offset_adjustment for int, 0 for float)
			// The counters were already declared before the if/else block
		int_param_reg_index = param_offset_adjustment;
		float_param_reg_index = 0;
		param_slot_index = static_cast<int>(param_offset_adjustment);
		stack_param_index = 0;

		for (size_t i = 0; i < func_decl.parameters.size(); ++i) {
			const auto& param = func_decl.parameters[i];
			int paramNumber = static_cast<int>(i) + param_offset_adjustment;

				// Platform-specific and type-aware offset calculation
			size_t max_int_regs = getMaxIntParamRegs<TWriterClass>();
			size_t max_float_regs = getMaxFloatParamRegs<TWriterClass>();
				// Reference parameters (including rvalue references) are passed as pointers,
				// so they should use integer registers regardless of the underlying type
			bool is_float_param = isIrFloatingPointType(toIrType(param.paramType())) && !param.pointer_depth.is_pointer() && !param.is_reference();

			std::optional<SysVAbiValueLayout> sysv_aggregate_layout;
			if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
				if (isIrStructType(toIrType(param.paramType())) && param.size_in_bits.value > 0 &&
					!param.pointer_depth.is_pointer() && !param.is_reference()) {
					sysv_aggregate_layout = TargetABI::classifySysVValue(
						param.type_index, param.size_in_bits, param.pointer_depth.value, param.is_reference());
				}
			}
			const bool aggregate_fits_registers = sysv_aggregate_layout.has_value() &&
				!sysv_aggregate_layout->isMemory() &&
				int_param_reg_index + sysv_aggregate_layout->integerRegisterCount() <= max_int_regs &&
				float_param_reg_index + sysv_aggregate_layout->sseRegisterCount() <= max_float_regs;
			const size_t aggregate_slot_count = sysv_aggregate_layout.has_value()
				? static_cast<size_t>((param.size_in_bits.value + 63) / 64)
				: 1;
			const bool scalar_fits_register = is_float_param
				? float_param_reg_index < max_float_regs
				: int_param_reg_index < max_int_regs;

				// Calculate offset based on whether this parameter comes from a register or stack.
				// For SysV two-register structs: struct base = more-negative slot so field_offset-based
				// access (base + field_offset) works correctly:
				//   bytes 0-7 (first reg)   stored at offset       = (param_slot_index+2)*-8
				//   bytes 8-15 (second reg) stored at offset+8     = (param_slot_index+1)*-8
			constexpr bool is_coff_format = !std::is_same_v<TWriterClass, ElfFileWriter>;
			int offset;
			if (is_coff_format) {
				const size_t position = static_cast<size_t>(paramNumber);
				if (is_variadic || position >= WIN64_INT_PARAM_REGS.size()) {
					offset = getWin64CalleeArgumentHomeOffset(position);
				} else {
					offset = -(coff_eh_param_home_bias + paramNumber + 1) * 8;
				}
				param_slot_index++;
			} else if (aggregate_fits_registers || (!sysv_aggregate_layout.has_value() && scalar_fits_register)) {
				const size_t home_slot_count = sysv_aggregate_layout.has_value() ? aggregate_slot_count : 1;
				offset = (param_slot_index + coff_eh_param_home_bias + static_cast<int>(home_slot_count)) * -8;
				param_slot_index += static_cast<int>(home_slot_count);
			} else {
					// Parameter comes from stack - calculate positive offset
					// Stack params start after: saved rbp [+0], return addr [+8], shadow space (32 on Win64, 0 on SysV)
					// Use stack_param_index (not type_specific_index - reg_threshold) so that mixed
					// float and int stack params get consecutive slots matching the caller's layout.
				offset = 16 + static_cast<int>(getShadowSpaceSize<TWriterClass>()) + static_cast<int>(stack_param_index) * 8;
				stack_param_index += aggregate_slot_count;
				param_slot_index += static_cast<int>(aggregate_slot_count);
			}

				// Phase 4: Use helper to get param name for map key
			variable_scopes.back().variables[param.getName()].offset = offset;
			variable_scopes.back().variables[param.getName()].size_in_bits = param.size_in_bits;

				// Track reference parameters by their stack offset (they need pointer dereferencing)
				// Win64 indirect aggregate parameters also have pointer-sized homes.
				// NOTE: Pointer parameters (T*) are NOT tracked - they hold pointer VALUES directly.
				// Explicit dereference (*ptr) is handled by handleDereference which loads from stack directly.
			const bool is_record = isIrStructType(toIrType(param.paramType())) && param.pointer_depth.value == 0;
			const bool is_passed_by_reference = recordParameterIsPassedIndirectly(param.is_reference(), is_record, param.size_in_bits.value, is_coff_format);
			if (is_passed_by_reference) {
				setReferenceInfo(offset, TypeIndex{0, param.paramType()}, param.size_in_bits.value, param.is_rvalue_reference(), TempVar{0});
			}

				// Add parameter to debug information
			uint32_t param_type_index = 0x74; // T_INT4 for int parameters
			if (param.pointer_depth.is_pointer()) {
				param_type_index = 0x603;  // T_64PVOID for pointer types
			} else {
				param_type_index = codeViewTypeIndex(param.paramType());
			}
				// Phase 4: Use helper to get param name
			std::string param_name_str(StringTable::getStringView(param.getName()));
			writer.add_function_parameter(param_name_str, param_type_index, offset);

			bool use_register = false;
			X64Register src_reg = X64Register::Count;
			std::array<X64Register, 2> aggregate_registers{X64Register::Count, X64Register::Count};
			if (is_coff_format) {
				const size_t position = static_cast<size_t>(paramNumber);
				if (position < WIN64_INT_PARAM_REGS.size()) {
					const Win64ScalarArgumentClass argument_class =
						is_float_param ? Win64ScalarArgumentClass::FloatingPoint
									   : Win64ScalarArgumentClass::Integer;
					src_reg = getWin64ScalarArgumentRegister(position, argument_class);
					use_register = true;
				}
			} else if (aggregate_fits_registers) {
				use_register = true;
				size_t integer_index = int_param_reg_index;
				size_t sse_index = float_param_reg_index;
				for (size_t eightbyte_index = 0; eightbyte_index < sysv_aggregate_layout->eightbyte_count; ++eightbyte_index) {
					if (sysv_aggregate_layout->eightbytes[eightbyte_index] == SysVRegisterClass::Integer) {
						aggregate_registers[eightbyte_index] = getIntParamReg<TWriterClass>(integer_index++);
					} else if (sysv_aggregate_layout->eightbytes[eightbyte_index] == SysVRegisterClass::Sse) {
						aggregate_registers[eightbyte_index] = getFloatParamReg<TWriterClass>(sse_index++);
					}
				}
				int_param_reg_index = integer_index;
				float_param_reg_index = sse_index;
			} else if (sysv_aggregate_layout.has_value()) {
				// SysV assigns an aggregate wholly to registers or wholly to the
				// overflow area. A failed aggregate assignment consumes no register.
			} else if (is_float_param) {
				if (float_param_reg_index < max_float_regs) {
					src_reg = getFloatParamReg<TWriterClass>(float_param_reg_index++);
					use_register = true;
				} else {
					float_param_reg_index++;	 // Still increment counter for stack params
				}
			} else {
				if (int_param_reg_index < max_int_regs) {
					src_reg = getIntParamReg<TWriterClass>(int_param_reg_index++);
					use_register = true;
				} else {
					int_param_reg_index++;  // Still increment counter for stack params
				}
			}

			if (use_register) {

				if (!sysv_aggregate_layout.has_value() && !is_float_param && !regAlloc.is_allocated(src_reg)) {
					regAlloc.allocateSpecific(src_reg, offset);
				}

				parameters.push_back({param.type_index, param.type_index.category(), param.size_in_bits.value,
					StringTable::getStringView(param.getName()), paramNumber, offset, src_reg,
					param.pointer_depth.value, param.is_reference(), sysv_aggregate_layout, aggregate_registers});
			}
		}
	}

		// Second pass: generate parameter storage code in the correct order

		// The callee is always responsible for homing its register parameters to the shadow space
		// (Windows x64) or its local frame (Linux). This ensures va_list/va_arg can walk a
		// contiguous memory region and that parameter values are accessible at their assigned offsets.
	constexpr bool is_coff_format_spill = !std::is_same_v<TWriterClass, ElfFileWriter>;
	if (is_variadic && is_coff_format_spill) {
			// Windows x64 variadic: home ALL register arg slots (named + variadic) to shadow space.
			// The caller must NOT pre-populate shadow space (doing so corrupts caller locals that
			// share those addresses). The callee owns shadow space homing per the x64 ABI.
		const size_t max_regs = getMaxIntParamRegs<TWriterClass>();
		for (size_t i = 0; i < max_regs; ++i) {
			const int slot_offset = getWin64CalleeArgumentHomeOffset(i);
			const X64Register source_reg = getIntParamReg<TWriterClass>(i);
			emitMovToFrame(source_reg, slot_offset, 64);
			regAlloc.release(source_reg);
		}
	} else {
		for (const auto& param : parameters) {
				// MSVC-STYLE: Store parameters using RBP-relative addressing
			bool is_float_param = (param.param_type == TypeCategory::Float || param.param_type == TypeCategory::Double) && !param.pointer_depth && !param.is_reference;

			if (param.sysv_aggregate_layout.has_value()) {
				for (size_t eightbyte_index = 0;
					 eightbyte_index < param.sysv_aggregate_layout->eightbyte_count;
					 ++eightbyte_index) {
					const X64Register source_reg = param.aggregate_registers[eightbyte_index];
					const int slot_size_bits = std::min(64, param.param_size - static_cast<int>(eightbyte_index * 64));
					if (param.sysv_aggregate_layout->eightbytes[eightbyte_index] == SysVRegisterClass::Integer) {
						emitMovToFrameBySize(source_reg, param.offset + static_cast<int>(eightbyte_index * 8), slot_size_bits);
					} else if (param.sysv_aggregate_layout->eightbytes[eightbyte_index] == SysVRegisterClass::Sse) {
						emitFloatMovToFrame(source_reg, param.offset + static_cast<int>(eightbyte_index * 8), slot_size_bits <= 32);
					} else if (param.sysv_aggregate_layout->eightbytes[eightbyte_index] == SysVRegisterClass::None) {
						continue;
					} else {
						throw InternalError("Unsupported SysV aggregate parameter register class");
					}
				}
			} else if (is_float_param) {
					// For floating-point parameters, use movss/movsd to store from XMM register
				bool is_float = (param.param_type == TypeCategory::Float);
				emitFloatMovToFrame(param.src_reg, param.offset, is_float);
			} else {
					// For integer parameters, use size-appropriate MOV
					// References are always passed as 64-bit pointers regardless of the type they refer to
				const bool is_record = param.param_type == TypeCategory::Struct && param.pointer_depth == 0;
				const bool is_passed_by_pointer = param.pointer_depth > 0 ||
					recordParameterIsPassedIndirectly(param.is_reference, is_record, param.param_size, is_coff_format_spill);
				int store_size = is_passed_by_pointer ? 64 : param.param_size;
				emitMovToFrameSized(
					SizedRegister{param.src_reg, 64, false},	 // source: 64-bit register
					SizedStackSlot{param.offset, store_size, isSignedType(param.param_type)}	 // dest
				);

					// Release the parameter register from the register allocator
					// Parameters are now on the stack, so the register allocator should not
					// think they're still in registers
				regAlloc.release(param.src_reg);
			}
		}
	}

		// For Linux (System V AMD64) variadic functions: Create register save area and va_list structure
		// On System V AMD64, variadic arguments are passed in registers, so we need to
		// save all potential variadic argument registers to a register save area and
		// create a va_list structure to track offsets
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
		if (is_variadic) {
				// System V AMD64 ABI register save area layout:
				// Integer registers: RDI, RSI, RDX, RCX, R8, R9  (6 registers * 8 bytes = 48 bytes)
				// Float registers: XMM0-XMM7  (8 registers * 16 bytes = 128 bytes, need full 16 for alignment)
				// Total register save area: 176 bytes
				//
				// Additionally, we need a va_list structure (compatible with System V AMD64):
				// struct __va_list_tag {
				//     unsigned int gp_offset;       // 4 bytes - offset into integer registers (0-48)
				//     unsigned int fp_offset;       // 4 bytes - offset into float registers (48-176)
				//     void *overflow_arg_area;      // 8 bytes - stack overflow area
				//     void *reg_save_area;          // 8 bytes - pointer to register save area
				// };  // Total: 24 bytes

				// Calculate layout offsets
			constexpr int INT_REG_AREA_SIZE = 6 * 8;		 // 48 bytes for integer registers
			constexpr int FLOAT_REG_AREA_SIZE = 8 * 16;	// 128 bytes for XMM registers
			constexpr int REG_SAVE_AREA_SIZE = INT_REG_AREA_SIZE + FLOAT_REG_AREA_SIZE;	// 176 bytes
			constexpr int VA_LIST_STRUCT_SIZE = 24;		// Size of va_list structure

				// Allocate space: register save area first, then va_list structure
			int32_t reg_save_area_base = variable_scopes.back().scope_stack_space - REG_SAVE_AREA_SIZE;
			int32_t va_list_struct_base = reg_save_area_base - VA_LIST_STRUCT_SIZE;
			current_function_varargs_reg_save_offset_ = reg_save_area_base;

				// Update the scope stack space to include both areas
			variable_scopes.back().scope_stack_space = va_list_struct_base;

				// Save all integer registers: RDI, RSI, RDX, RCX, R8, R9 at offsets 0-47
				// (RDI is the first fixed param but we save it for completeness)
			constexpr X64Register int_regs[] = {
				X64Register::RDI,  // Offset 0
				X64Register::RSI,  // Offset 8
				X64Register::RDX,  // Offset 16
				X64Register::RCX,  // Offset 24
				X64Register::R8,	 // Offset 32
				X64Register::R9	// Offset 40
			};
			constexpr size_t INT_REG_COUNT = sizeof(int_regs) / sizeof(int_regs[0]);
			static_assert(INT_REG_COUNT == 6, "System V AMD64 ABI has exactly 6 integer argument registers");

				// Number of XMM registers saved in register save area (System V AMD64 ABI)
			constexpr size_t FLOAT_REG_COUNT = 8;

			for (size_t i = 0; i < INT_REG_COUNT; ++i) {
				int32_t offset = reg_save_area_base + static_cast<int32_t>(i * 8);
				emitMovToFrameSized(
					SizedRegister{int_regs[i], 64, false},  // source: 64-bit register
					SizedStackSlot{offset, 64, false}  // dest: 64-bit stack slot
				);
			}

				// Save all float registers: XMM0-XMM7 at offsets 48-175
				// Use full 16 bytes per register for proper alignment
			for (size_t i = 0; i < FLOAT_REG_COUNT; ++i) {
				X64Register xmm_reg = static_cast<X64Register>(static_cast<int>(X64Register::XMM0) + i);
				int32_t offset = reg_save_area_base + INT_REG_AREA_SIZE + static_cast<int32_t>(i * 16);
				emitMovdquToFrame(xmm_reg, offset);
			}

				// Register special variables for va_list structure and register save area
			variable_scopes.back().variables[StringTable::getOrInternStringHandle("__varargs_va_list_struct__")].offset = va_list_struct_base;
			variable_scopes.back().variables[StringTable::getOrInternStringHandle("__varargs_reg_save_area__")].offset = reg_save_area_base;

				// Initialize the va_list structure fields directly in the function prologue
				// This avoids IR complexity with pointer arithmetic and dereferencing
				// Structure layout (24 bytes total):
				//   unsigned int gp_offset;       // offset 0 (4 bytes): Skip fixed integer parameters in registers
				//   unsigned int fp_offset;       // offset 4 (4 bytes): Skip fixed float parameters in registers
				//   void *overflow_arg_area;      // offset 8 (8 bytes): NULL for now (not used for register args)
				//   void *reg_save_area;          // offset 16 (8 bytes): Pointer to register save area base

				// Calculate gp_offset: skip registers used by fixed integer parameters
				// Each integer register slot is 8 bytes, capped at 6 (INT_REG_COUNT)
			size_t fixed_int_params = std::min(int_param_reg_index, static_cast<size_t>(INT_REG_COUNT));
			int initial_gp_offset = static_cast<int>(fixed_int_params * 8);

				// Calculate fp_offset: skip registers used by fixed float parameters
				// Float registers start at offset 48 (after integer registers), each is 16 bytes
			size_t fixed_float_params = std::min(float_param_reg_index, FLOAT_REG_COUNT);
			int initial_fp_offset = INT_REG_AREA_SIZE + static_cast<int>(fixed_float_params * 16);

				// Load va_list structure base address into RAX
			emitLeaFromFrame(X64Register::RAX, va_list_struct_base);

				// Store gp_offset at [RAX + 0]
			emitMovDwordPtrImmToRegOffset(X64Register::RAX, 0, initial_gp_offset);

				// Store fp_offset at [RAX + 4]
			emitMovDwordPtrImmToRegOffset(X64Register::RAX, 4, initial_fp_offset);

				// Store overflow_arg_area at [RAX + 8]
				// For System V AMD64 ABI, overflow arguments are passed on the stack
				// by the caller. They start at [RBP+16] (after saved RBP and return address).
				// LEA RCX, [RBP + 16] then store to [RAX + 8]
			emitLeaFromFrame(X64Register::RCX, 16);	// overflow args are at RBP+16
			emitMovQwordPtrRegToRegOffset(X64Register::RAX, 8, X64Register::RCX);

				// Store reg_save_area pointer at [RAX + 16]
				// Load register save area address into RCX
			emitLeaFromFrame(X64Register::RCX, reg_save_area_base);
			emitMovQwordPtrRegToRegOffset(X64Register::RAX, 16, X64Register::RCX);
		}
	}
}

template <class TWriterClass>
int IrToObjConverter<TWriterClass>::getActualVariableSize(VariableKey var_key, int default_size) const {
	if (variable_scopes.empty()) {
		return default_size;
	}

	const VariableInfo* info = findVariableInfo(var_key);
	if (info != nullptr && info->size_in_bits.is_set()) {
		return info->size_in_bits.value;
	}

	return default_size;
}

template <class TWriterClass>
int32_t IrToObjConverter<TWriterClass>::ensureCatchFuncletReturnSlot() {
	if (catch_funclet_return_slot_offset_ != 0) {
		return catch_funclet_return_slot_offset_;
	}

	if (current_function_reserved_catch_return_slot_size_ >= 16) {
		uint32_t base_named_vars_size = current_function_named_vars_size_ - current_function_reserved_catch_ref_temp_size_ - current_function_reserved_catch_obj_padding_size_ - current_function_reserved_catch_return_slot_size_;
		int32_t reserved_base = -static_cast<int32_t>(base_named_vars_size + current_function_reserved_catch_ref_temp_size_ + current_function_reserved_catch_obj_padding_size_);
		catch_funclet_return_slot_offset_ = reserved_base - 8;
	} else if (variable_scopes.empty()) {
		catch_funclet_return_slot_offset_ = -8;
	} else {
		StackVariableScope& current_scope = variable_scopes.back();
		int32_t reserved_slot = static_cast<int32_t>(current_scope.scope_stack_space - 8);
		current_scope.scope_stack_space = reserved_slot;
		catch_funclet_return_slot_offset_ = reserved_slot;
	}
	// Shared with unaligned catch funclets and the post-and parent continuation.
	registerCanonicalTopFrameOffset(catch_funclet_return_slot_offset_);
	return catch_funclet_return_slot_offset_;
}

template <class TWriterClass>
int32_t IrToObjConverter<TWriterClass>::ensureCatchFuncletReturnFlagSlot() {
	if (catch_funclet_return_flag_slot_offset_ != 0) {
		return catch_funclet_return_flag_slot_offset_;
	}

	if (current_function_reserved_catch_return_slot_size_ >= 16) {
		uint32_t base_named_vars_size = current_function_named_vars_size_ - current_function_reserved_catch_ref_temp_size_ - current_function_reserved_catch_obj_padding_size_ - current_function_reserved_catch_return_slot_size_;
		int32_t reserved_base = -static_cast<int32_t>(base_named_vars_size + current_function_reserved_catch_ref_temp_size_ + current_function_reserved_catch_obj_padding_size_);
		catch_funclet_return_flag_slot_offset_ = reserved_base - 16;
	} else if (variable_scopes.empty()) {
		catch_funclet_return_flag_slot_offset_ = -16;
	} else {
		StackVariableScope& current_scope = variable_scopes.back();
		int32_t reserved_slot = static_cast<int32_t>(current_scope.scope_stack_space - 8);
		current_scope.scope_stack_space = reserved_slot;
		catch_funclet_return_flag_slot_offset_ = reserved_slot;
	}
	registerCanonicalTopFrameOffset(catch_funclet_return_flag_slot_offset_);
	return catch_funclet_return_flag_slot_offset_;
}

template <class TWriterClass>
StringHandle IrToObjConverter<TWriterClass>::getOrCreateCatchContinuationFixupLabel(StringHandle continuation_handle) {
	auto it = catch_continuation_fixup_map_.find(continuation_handle);
	if (it != catch_continuation_fixup_map_.end()) {
		return it->second;
	}

	StringBuilder fixup_sb;
	fixup_sb.append("__catch_fixup_")
		.append(static_cast<uint64_t>(current_function_offset_))
		.append("_")
		.append(static_cast<uint64_t>(catch_continuation_fixup_map_.size()));
	StringHandle fixup_handle = StringTable::getOrInternStringHandle(fixup_sb.commit());
	catch_continuation_fixup_map_[continuation_handle] = fixup_handle;
	return fixup_handle;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitCopyIndirectValueToReturnSlot(
	int32_t src_pointer_offset, int32_t struct_size_bits) {
	auto return_slot_it = variable_scopes.back().variables.find(
		StringTable::getOrInternStringHandle("__return_slot"));
	if (return_slot_it == variable_scopes.back().variables.end()) {
		return;
	}
	const int32_t return_slot_param_offset = return_slot_it->second.offset;
	const int struct_size_bytes = struct_size_bits / 8;
	X64Register src_reg = allocateRegisterWithSpilling();
	emitMovFromFrame(src_reg, src_pointer_offset);
	X64Register dest_reg = allocateRegisterWithSpilling();
	emitMovFromFrame(dest_reg, return_slot_param_offset);
	X64Register temp_reg = allocateRegisterWithSpilling();
	int bytes_copied = 0;
	while (bytes_copied + 8 <= struct_size_bytes) {
		emitMovFromMemory(temp_reg, src_reg, bytes_copied, 8);
		emitStoreToMemory(textSectionData, temp_reg, dest_reg, bytes_copied, 8);
		bytes_copied += 8;
	}
	if (bytes_copied + 4 <= struct_size_bytes) {
		emitMovFromMemory(temp_reg, src_reg, bytes_copied, 4);
		emitStoreToMemory(textSectionData, temp_reg, dest_reg, bytes_copied, 4);
		bytes_copied += 4;
	}
	if (bytes_copied + 2 <= struct_size_bytes) {
		emitMovFromMemory(temp_reg, src_reg, bytes_copied, 2);
		emitStoreToMemory(textSectionData, temp_reg, dest_reg, bytes_copied, 2);
		bytes_copied += 2;
	}
	if (bytes_copied + 1 <= struct_size_bytes) {
		emitMovFromMemory(temp_reg, src_reg, bytes_copied, 1);
		emitStoreToMemory(textSectionData, temp_reg, dest_reg, bytes_copied, 1);
		bytes_copied += 1;
	}
	regAlloc.release(temp_reg);
	regAlloc.release(dest_reg);
	regAlloc.release(src_reg);
	// Both Win64 and SysV require the hidden return-slot pointer in RAX so
	// callers that forward aggregates observe a valid source.
	spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
	emitMovFromFrame(X64Register::RAX, return_slot_param_offset);
	FLASH_LOG_FORMAT(Codegen, Debug,
		"Copied indirect value of {} bytes to return slot at offset {}",
		struct_size_bytes, return_slot_param_offset);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleReturn(const IrInstruction& instruction) {
	FLASH_LOG(Codegen, Debug, "handleReturn called");

	if (variable_scopes.empty()) {
		FLASH_LOG(Codegen, Error, "FATAL [handleReturn]: variable_scopes is EMPTY!");
		std::abort();
	}

	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
		if (inside_catch_handler_ && g_enable_exceptions) {
				// Flush all dirty registers to ensure the return value is safely spilled to
				// the stack before we call __cxa_end_catch (which clobbers caller-saved regs).
			flushAllDirtyRegisters();

				// Count how many nested catch handlers we need to unwind through.
				// The current handler counts as 1; for each saved context entry that
				// was also inside a catch handler, add one more.
			int catch_depth = 1;
			for (auto it = catch_codegen_context_stack_.rbegin(); it != catch_codegen_context_stack_.rend(); ++it) {
				if (it->inside_catch_handler) {
					++catch_depth;
				} else {
					break;
				}
			}

				// Call __cxa_end_catch for each active catch level, innermost first.
			for (int i = 0; i < catch_depth; ++i) {
				emitCall("__cxa_end_catch");
			}

				// The __cxa_end_catch calls clobbered caller-saved registers.
				// Reset the register allocator so the return value is reloaded from memory.
			regAlloc.reset();

			inside_catch_handler_ = false;
		}
	}

		// Add line mapping for the return statement itself
	if (instruction.getLineNumber() > 0) {
		addLineMapping(instruction.getLineNumber());
	}

		// Check for typed payload first
	if (instruction.hasTypedPayload()) {
		const auto& ret_op = instruction.getTypedPayload<ReturnOp>();

			// Void return - no value to return
		if (current_function_returns_this_) {
			const auto receiver = StringTable::getOrInternStringHandle("this");
			spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
			emitMovFromFrame(X64Register::RAX, getVariableOffsetOrThrow(receiver, "Constructor ABI receiver return"));
		} else if (ret_op.reuses_return_slot && current_function_has_hidden_return_param_) {
			auto return_slot_it = variable_scopes.back().variables.find(StringTable::getOrInternStringHandle("__return_slot"));
			if (return_slot_it == variable_scopes.back().variables.end()) {
				throw InternalError("NRVO return has no hidden return slot");
			}
			spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
			emitMovFromFrame(X64Register::RAX, return_slot_it->second.offset);
		} else if (!ret_op.return_value.has_value()) {
				// Fall through to epilogue generation below
		} else {
				// Return with value
			const auto& ret_val = ret_op.return_value.value();

				// Debug: log what type of return value we have
			if (std::holds_alternative<unsigned long long>(ret_val)) {
				FLASH_LOG(Codegen, Debug, "Return value type: unsigned long long");
			} else if (std::holds_alternative<TempVar>(ret_val)) {
				FLASH_LOG(Codegen, Debug, "Return value type: TempVar");
			} else if (std::holds_alternative<StringHandle>(ret_val)) {
				FLASH_LOG(Codegen, Debug, "Return value type: StringHandle");
			} else if (std::holds_alternative<double>(ret_val)) {
				FLASH_LOG(Codegen, Debug, "Return value type: double");
			} else {
				FLASH_LOG(Codegen, Debug, "Return value type: UNKNOWN");
			}

			if (std::holds_alternative<unsigned long long>(ret_val)) {
				unsigned long long returnValue = std::get<unsigned long long>(ret_val);
				// Value is already normalized by emitReturn at IR generation time.
				// Here we only dispatch based on return_size to emit the correct instruction.
				spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);

				if (ret_op.return_size > 32) {
					std::array<uint8_t, 10> movRaxImmedInst = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0};
					for (size_t i = 0; i < 8; ++i) {
						movRaxImmedInst[i + 2] = (returnValue >> (8 * i)) & 0xFF;
					}
					textSectionData.insert(textSectionData.end(), movRaxImmedInst.begin(), movRaxImmedInst.end());
				} else {
						// mov eax, immediate instruction has a fixed size of 5 bytes
					std::array<uint8_t, 5> movEaxImmedInst = {0xB8, 0, 0, 0, 0};
					const uint32_t lower32 = static_cast<uint32_t>(returnValue);
					for (size_t i = 0; i < 4; ++i) {
						movEaxImmedInst[i + 1] = (lower32 >> (8 * i)) & 0xFF;
					}
					textSectionData.insert(textSectionData.end(), movEaxImmedInst.begin(), movEaxImmedInst.end());
				}
			} else if (std::holds_alternative<TempVar>(ret_val)) {
					// Handle temporary variable (stored on stack)
				auto return_var = std::get<TempVar>(ret_val);
				const int32_t return_offset = getStackOffsetFromTempVar(return_var, ret_op.return_size);
				[[maybe_unused]] const StackVariableScope& current_scope = variable_scopes.back();
				const int return_size_bits = temporarySlot(return_var).size_bits;

				FLASH_LOG_FORMAT(Codegen, Debug,
								 "handleReturn TempVar path: return_var={}, offset={}",
								 return_var.var_number, return_offset);

					// Check if return type is float/double
				bool is_float_return = currentFunctionReturnsFloatingPointInXmm0();

				bool handled_reference_return = false;
				{
					const bool by_value_record_return =
						!current_function_returns_reference_ &&
						!current_function_returns_pointer_ &&
						isIrStructType(toIrType(ret_op.return_type_index.category())) &&
						ret_op.return_size > 0;
					auto lv_info_opt = getTempVarLValueInfo(return_var);
					if (lv_info_opt.has_value() &&
						(current_function_returns_reference_ ||
						 (ret_op.return_storage == ValueStorage::ContainsAddress && !by_value_record_return))) {
						const LValueInfo& lv_info = lv_info_opt.value();
						auto loadBaseAddress = [&](const std::variant<StringHandle, TempVar, LocalVarId>& base, bool base_is_pointer) -> bool {
							int base_offset = 0;
							if (std::holds_alternative<StringHandle>(base)) {
								auto base_name = std::get<StringHandle>(base);
								if (base_name == StringTable::getOrInternStringHandle("this") && current_function_this_offset_ != 0) {
									base_offset = current_function_this_offset_;
								} else {
									auto offset_opt = findIdentifierStackOffset(base_name);
									if (!offset_opt.has_value()) {
										return false;
									}
									base_offset = offset_opt.value();
								}
							} else if (const auto* base_local = std::get_if<LocalVarId>(&base)) {
								auto offset_opt = findIdentifierStackOffset(VariableKey{*base_local});
								if (!offset_opt.has_value()) {
									return false;
								}
								base_offset = offset_opt.value();
							} else {
								base_offset = getStackOffsetFromTempVar(std::get<TempVar>(base));
							}

							if (base_is_pointer) {
								spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
								emitMovFromFrame(X64Register::RAX, base_offset);
							} else {
								spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
								emitLeaFromFrame(X64Register::RAX, base_offset);
							}
							return true;
						};

						switch (lv_info.kind) {
						case LValueInfo::Kind::Indirect:
						case LValueInfo::Kind::ReferenceDeref: {
							if (loadBaseAddress(lv_info.base, true)) {
								if (lv_info.offset != 0) {
									emitAddImmToReg(textSectionData, X64Register::RAX, lv_info.offset);
								}
								handled_reference_return = true;
							}
							break;
						}
						case LValueInfo::Kind::Direct: {
							if (loadBaseAddress(lv_info.base, false)) {
								if (lv_info.offset != 0) {
									emitAddImmToReg(textSectionData, X64Register::RAX, lv_info.offset);
								}
								handled_reference_return = true;
							}
							break;
						}
						case LValueInfo::Kind::ArrayElement: {
							const int element_size_bits = std::max(8, get_type_size_bits(ret_op.return_type_index.category()));
							const int element_size_bytes = element_size_bits / 8;
							auto loadArrayBaseAddress = [&](const std::variant<StringHandle, TempVar, LocalVarId>& base, bool base_holds_address) -> bool {
								if (const auto* base_name = std::get_if<StringHandle>(&base)) {
									std::string_view base_view = StringTable::getStringView(*base_name);
							FLASH_LOG_FORMAT(Codegen, Debug, "loadArrayBaseAddress: base_view='{}', base_holds_address={}", base_view, base_holds_address);
									if (size_t dot_pos = base_view.find('.'); dot_pos != std::string_view::npos) {
										StringHandle object_name = StringTable::getOrInternStringHandle(base_view.substr(0, dot_pos));
										int object_offset = 0;
										if (object_name == StringTable::getOrInternStringHandle("this") && current_function_this_offset_ != 0) {
											object_offset = current_function_this_offset_;
										} else {
											auto object_offset_opt = findIdentifierStackOffset(object_name);
											if (!object_offset_opt.has_value()) {
												return false;
											}
											object_offset = object_offset_opt.value();
										}
										if (base_holds_address) {
											spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
											emitMovFromFrame(X64Register::RAX, object_offset);
										} else {
											spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
											emitLeaFromFrame(X64Register::RAX, object_offset);
										}
										return true;
									}

									auto base_offset_opt = findIdentifierStackOffset(*base_name);
									if (!base_offset_opt.has_value()) {
										return false;
									}
									spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
									if (base_holds_address) {
										emitMovFromFrame(X64Register::RAX, base_offset_opt.value());
									} else {
										emitLeaFromFrame(X64Register::RAX, base_offset_opt.value());
									}
									return true;
								}

								if (const auto* base_local = std::get_if<LocalVarId>(&base)) {
									auto base_offset_opt = findIdentifierStackOffset(VariableKey{*base_local});
									if (!base_offset_opt.has_value()) {
										return false;
									}
									spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
									if (base_holds_address) {
										emitMovFromFrame(X64Register::RAX, base_offset_opt.value());
									} else {
										emitLeaFromFrame(X64Register::RAX, base_offset_opt.value());
									}
									return true;
								}

								spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
								emitMovFromFrame(X64Register::RAX, getStackOffsetFromTempVar(std::get<TempVar>(base)));
								return true;
							};

							if (loadArrayBaseAddress(lv_info.base, lv_info.base_holds_address)) {
								if (lv_info.offset != 0) {
									emitAddImmToReg(textSectionData, X64Register::RAX, lv_info.offset);
								}
								if (lv_info.array_index.has_value()) {
									if (std::holds_alternative<unsigned long long>(*lv_info.array_index)) {
										const int64_t index_value = static_cast<int64_t>(std::get<unsigned long long>(*lv_info.array_index));
										if (index_value != 0) {
											emitAddImmToReg(textSectionData, X64Register::RAX, index_value * element_size_bytes);
										}
									} else if (std::holds_alternative<TempVar>(*lv_info.array_index)) {
										TempVar index_var = std::get<TempVar>(*lv_info.array_index);
										int64_t index_offset = getStackOffsetFromTempVar(index_var);
										emitMovFromFrameSized(
											SizedRegister{X64Register::RCX, 64, false},
											SizedStackSlot{static_cast<int32_t>(index_offset), 64, true});
										emitMultiplyRCXByElementSize(textSectionData, element_size_bytes);
										emitAddRAXRCX(textSectionData);
									} else if (std::holds_alternative<StringHandle>(*lv_info.array_index) || std::holds_alternative<LocalVarId>(*lv_info.array_index)) {
										auto index_offset_opt = findIdentifierStackOffset(variableKeyOf(*lv_info.array_index).value());
										if (!index_offset_opt.has_value()) {
											break;
										}
										emitMovFromFrameSized(
											SizedRegister{X64Register::RCX, 64, false},
											SizedStackSlot{static_cast<int32_t>(index_offset_opt.value()), 64, true});
										emitMultiplyRCXByElementSize(textSectionData, element_size_bytes);
										emitAddRAXRCX(textSectionData);
									}
								}
								handled_reference_return = true;
							}
							break;
						}
						case LValueInfo::Kind::Member: {
							bool base_is_pointer = lv_info.is_pointer_to_member;
							if (loadBaseAddress(lv_info.base, base_is_pointer)) {
								if (!base_is_pointer) {
									emitAddImmToReg(textSectionData, X64Register::RAX, lv_info.offset);
								} else if (lv_info.offset != 0) {
									emitAddImmToReg(textSectionData, X64Register::RAX, lv_info.offset);
								}
								handled_reference_return = true;
							} else if (std::holds_alternative<StringHandle>(lv_info.base) &&
									   std::get<StringHandle>(lv_info.base) == StringTable::getOrInternStringHandle("this")) {
								auto this_it = current_scope.variables.find(StringTable::getOrInternStringHandle("this"));
								if (this_it != current_scope.variables.end()) {
									if (base_is_pointer) {
										spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
										emitMovFromFrame(X64Register::RAX, this_it->second.offset);
									} else {
										spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
										emitLeaFromFrame(X64Register::RAX, this_it->second.offset);
									}
									if (lv_info.offset != 0) {
										emitAddImmToReg(textSectionData, X64Register::RAX, lv_info.offset);
									}
									handled_reference_return = true;
								}
							}
							break;
						}
						default:
							break;
						case LValueInfo::Kind::Global: {
									// Returning a T& or T&& reference to a global: emit RIP-relative LEA
							StringHandle global_name = std::get<StringHandle>(lv_info.base);
							spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
							uint32_t reloc_offset = emitLeaRipRelative(X64Register::RAX);
							pending_global_relocations_.push_back({reloc_offset, global_name, IMAGE_REL_AMD64_REL32});
							if (lv_info.offset != 0) {
								emitAddImmToReg(textSectionData, X64Register::RAX, lv_info.offset);
							}
							handled_reference_return = true;
							break;
						}
						}

						if (handled_reference_return) {
							regAlloc.flushSingleDirtyRegister(X64Register::RAX);
						}
					}
				}

				if (handled_reference_return) {
						// Address already loaded into RAX for reference return
				} else {
					int var_offset = return_offset;

						// Ensure stack space is allocated for large structs being returned
						// The TempVar might have been pre-allocated with default size, so re-check with actual size
					if (ret_op.return_size > 64) {
							// Call getStackOffsetFromTempVar with the correct size to extend scope if needed
						getStackOffsetFromTempVar(return_var, ret_op.return_size);
					}

					// Check if this is a reference variable - if so, dereference it
						// EXCEPT when the function itself returns a reference - in that case, return the address as-is
						// Also dereference rvalue references (from std::move) when returning by value
					auto ref_info = getIndirectStackInfo(var_offset);
					if (ref_info.has_value() &&
						(ref_info->is_rvalue_reference || shouldImplicitlyDeref(ref_info.value())) &&
						!current_function_returns_reference_) {
							// This is a reference and function returns by value
							// Check if function uses hidden return parameter (struct return)
						if (current_function_has_hidden_return_param_) {
							// Returning a by-value aggregate (or a reference to one) from a
							// struct-returning function: copy the pointee into the return slot.
							FLASH_LOG(Codegen, Debug, "handleReturn: Copying struct via reference at offset ", var_offset);
							emitCopyIndirectValueToReturnSlot(var_offset, ret_op.return_size);
						} else {
								// Scalar return by value - load pointer and dereference
							FLASH_LOG(Codegen, Debug, "handleReturn: Dereferencing reference at offset ", var_offset);
							X64Register ptr_reg = X64Register::RAX;
							spillAndInvalidateRegisterForManualOverwrite(ptr_reg);
							emitMovFromFrame(ptr_reg, var_offset);  // Load the pointer
								// Dereference to get the value
							int value_size_bytes = ref_info->value_size_bits.value / 8;
							emitMovFromMemory(ptr_reg, ptr_reg, 0, value_size_bytes);
								// Value is now in RAX, ready to return
						}
					} else if (ref_info.has_value() && current_function_returns_reference_) {
							// This is a reference and function returns a reference - return the address itself
						FLASH_LOG(Codegen, Debug, "handleReturn: Returning reference address from offset ", var_offset);
						X64Register ptr_reg = X64Register::RAX;
						spillAndInvalidateRegisterForManualOverwrite(ptr_reg);
						emitMovFromFrame(ptr_reg, var_offset);  // Load the pointer (address)
							// Address is now in RAX, ready to return
					} else {
							// Not a reference - normal variable return
							// Get the actual size of the variable being returned
						int var_size = return_size_bits;

							// Check if function uses hidden return parameter (RVO/NRVO)
							// Only skip copy if this specific return value is RVO-eligible (was constructed via RVO)
						bool is_rvo_eligible = isTempVarRVOEligible(return_var);
						FLASH_LOG_FORMAT(Codegen, Debug,
										 "Return statement check: hidden_param={}, rvo_eligible={}, return_var={}",
										 current_function_has_hidden_return_param_, is_rvo_eligible, return_var.var_number);

						if (current_function_has_hidden_return_param_ && is_rvo_eligible) {
							FLASH_LOG_FORMAT(Codegen, Debug,
											 "Return statement in function with hidden return parameter - RVO-eligible struct already in return slot at offset {}",
											 var_offset);
								// Struct already constructed in return slot via RVO
								// For System V ABI: must return the hidden parameter (return slot address) in RAX
							auto return_slot_it = variable_scopes.back().variables.find(StringTable::getOrInternStringHandle("__return_slot"));
							if (return_slot_it != variable_scopes.back().variables.end()) {
								int return_slot_param_offset = return_slot_it->second.offset;
								spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
								emitMovFromFrame(X64Register::RAX, return_slot_param_offset);
							}
						} else if (current_function_has_hidden_return_param_) {
								// Function uses hidden return param but this value is NOT RVO-eligible
								// Need to copy the struct to the return slot
							FLASH_LOG_FORMAT(Codegen, Debug,
											 "Return statement: copying non-RVO struct from offset {} to return slot (var_size={} bits)",
											 var_offset, var_size);

								// Load return slot address from __return_slot parameter
							auto return_slot_it = variable_scopes.back().variables.find(StringTable::getOrInternStringHandle("__return_slot"));
							if (return_slot_it != variable_scopes.back().variables.end()) {
								int return_slot_param_offset = return_slot_it->second.offset;
									// Load the address from __return_slot into a register
								X64Register dest_reg = X64Register::RDI;
								spillAndInvalidateRegisterForManualOverwrite(dest_reg);
								emitMovFromFrame(dest_reg, return_slot_param_offset);

								FLASH_LOG_FORMAT(Codegen, Debug,
												 "Copying struct: size={} bytes, from offset {}, return_slot_param at offset {}",
												 var_size / 8, var_offset, return_slot_param_offset);

									// Copy struct from var_offset to address in dest_reg
									// Copy in 8-byte chunks, then handle remaining bytes (4, 2, 1)
								int struct_size_bytes = var_size / 8;
								int bytes_copied = 0;
								spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);

									// Copy 8-byte chunks
								while (bytes_copied + 8 <= struct_size_bytes) {
									emitMovFromFrame(X64Register::RAX, var_offset + bytes_copied);
									emitStoreToMemory(textSectionData, X64Register::RAX, dest_reg, bytes_copied, 8);
									bytes_copied += 8;
								}

									// Handle remaining bytes (4, 2, 1)
								if (bytes_copied + 4 <= struct_size_bytes) {
									emitMovFromFrameBySize(X64Register::RAX, var_offset + bytes_copied, 32);
									emitStoreToMemory(textSectionData, X64Register::RAX, dest_reg, bytes_copied, 4);
									bytes_copied += 4;
								}
								if (bytes_copied + 2 <= struct_size_bytes) {
									emitMovFromFrameBySize(X64Register::RAX, var_offset + bytes_copied, 16);
									emitStoreToMemory(textSectionData, X64Register::RAX, dest_reg, bytes_copied, 2);
									bytes_copied += 2;
								}
								if (bytes_copied + 1 <= struct_size_bytes) {
									emitMovFromFrameBySize(X64Register::RAX, var_offset + bytes_copied, 8);
									emitStoreToMemory(textSectionData, X64Register::RAX, dest_reg, bytes_copied, 1);
									bytes_copied += 1;
								}

								regAlloc.release(dest_reg);

								FLASH_LOG_FORMAT(Codegen, Debug,
												 "Struct copy complete: copied {} bytes", bytes_copied);

								// Both Win64 and SysV require the hidden return-slot pointer in
								// RAX so callers that forward aggregates observe a valid source.
								spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
								emitMovFromFrame(X64Register::RAX, return_slot_param_offset);
							}
						} else if (is_float_return) {
								// Load floating-point value into XMM0
							bool is_float = (ret_op.return_size == 32);
							spillAndInvalidateRegisterForManualOverwrite(X64Register::XMM0);
							emitFloatMovFromFrame(X64Register::XMM0, var_offset, is_float);
						} else {
							emitIntegerOrAggregateReturnValue(
								ret_op.return_type_index, SizeInBits{var_size}, var_offset,
								regAlloc.tryGetStackVariableRegister(var_offset));
						}
					}
				}
			} else if (std::holds_alternative<StringHandle>(ret_val) || std::holds_alternative<LocalVarId>(ret_val)) {
					// Handle named variable or local id
				const VariableKey ret_key = variableKeyOf(ret_val).value();
				const StringHandle var_name_handle = std::holds_alternative<StringHandle>(ret_key)
					? std::get<StringHandle>(ret_key)
					: StringHandle{};
				const VariableInfo* it = findVariableInfo(ret_key);
				if (it != nullptr) {
					int var_offset = it->offset;

						// Check if this is a reference variable - if so, dereference it
						// EXCEPT when the function itself returns a reference - in that case, return the address as-is
						// ALSO skip dereferencing if this is 'this' or holds_address_only is set (pointer, not reference)
					auto ref_info = getIndirectStackInfo(var_offset);
					if (ref_info.has_value() && shouldImplicitlyDeref(ref_info.value()) && !current_function_returns_reference_) {
						if (current_function_has_hidden_return_param_) {
							// A by-value aggregate parameter or a reference to an aggregate:
							// copy the pointee into the caller's hidden return slot.
							FLASH_LOG(Codegen, Debug, "handleReturn: Copying struct via reference at offset ", var_offset);
							emitCopyIndirectValueToReturnSlot(var_offset, ret_op.return_size);
						} else {
							// Scalar value - load the pointer and dereference it.
							FLASH_LOG(Codegen, Debug, "handleReturn: Dereferencing named reference at offset ", var_offset);
							X64Register ptr_reg = X64Register::RAX;
							spillAndInvalidateRegisterForManualOverwrite(ptr_reg);
							emitMovFromFrame(ptr_reg, var_offset);  // Load the pointer
							// Dereference to get the value
							int value_size_bytes = ref_info->value_size_bits.value / 8;
							emitMovFromMemory(ptr_reg, ptr_reg, 0, value_size_bytes);
							// Value is now in RAX, ready to return
						}
					} else if (ref_info.has_value() && shouldImplicitlyDeref(ref_info.value()) && current_function_returns_reference_) {
							// This is a reference and function returns a reference - return the address itself
						FLASH_LOG(Codegen, Debug, "handleReturn: Returning named reference address at offset ", var_offset);
						X64Register ptr_reg = X64Register::RAX;
						spillAndInvalidateRegisterForManualOverwrite(ptr_reg);
						emitMovFromFrame(ptr_reg, var_offset);  // Load the pointer (address)
							// Address is now in RAX, ready to return
					} else {
							// Not a reference - normal variable return
							// Get the actual size of the variable being returned
						int var_size = getActualVariableSize(ret_key, ret_op.return_size);

							// Check if return type is float/double
						bool is_float_return = currentFunctionReturnsFloatingPointInXmm0();

							// Check if function uses hidden return parameter (for struct returns)
						if (current_function_has_hidden_return_param_) {
								// Function uses hidden return param - need to copy struct to return slot
							FLASH_LOG_FORMAT(Codegen, Debug,
											 "Return statement (StringHandle): copying struct '{}' from offset {} to return slot (size={} bits)",
											 (var_name_handle.isValid() ? StringTable::getStringView(var_name_handle) : std::string_view{"<local>"}), var_offset, var_size);

								// Load return slot address from __return_slot parameter
							auto return_slot_it = variable_scopes.back().variables.find(StringTable::getOrInternStringHandle("__return_slot"));
							if (return_slot_it != variable_scopes.back().variables.end()) {
								int return_slot_param_offset = return_slot_it->second.offset;
									// Load the address from __return_slot into a register
								X64Register dest_reg = X64Register::RDI;
								spillAndInvalidateRegisterForManualOverwrite(dest_reg);
								emitMovFromFrame(dest_reg, return_slot_param_offset);

								FLASH_LOG_FORMAT(Codegen, Debug,
												 "Copying struct: size={} bytes, from offset {}, return_slot_param at offset {}",
												 var_size / 8, var_offset, return_slot_param_offset);

									// Copy struct from var_offset to address in dest_reg
									// Copy in 8-byte chunks, then handle remaining bytes (4, 2, 1)
								int struct_size_bytes = var_size / 8;
								int bytes_copied = 0;
								spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);

									// Copy 8-byte chunks
								while (bytes_copied + 8 <= struct_size_bytes) {
									emitMovFromFrame(X64Register::RAX, var_offset + bytes_copied);
									emitStoreToMemory(textSectionData, X64Register::RAX, dest_reg, bytes_copied, 8);
									bytes_copied += 8;
								}

									// Handle remaining bytes (4, 2, 1)
								if (bytes_copied + 4 <= struct_size_bytes) {
									emitMovFromFrameBySize(X64Register::RAX, var_offset + bytes_copied, 32);
									emitStoreToMemory(textSectionData, X64Register::RAX, dest_reg, bytes_copied, 4);
									bytes_copied += 4;
								}
								if (bytes_copied + 2 <= struct_size_bytes) {
									emitMovFromFrameBySize(X64Register::RAX, var_offset + bytes_copied, 16);
									emitStoreToMemory(textSectionData, X64Register::RAX, dest_reg, bytes_copied, 2);
									bytes_copied += 2;
								}
								if (bytes_copied + 1 <= struct_size_bytes) {
									emitMovFromFrameBySize(X64Register::RAX, var_offset + bytes_copied, 8);
									emitStoreToMemory(textSectionData, X64Register::RAX, dest_reg, bytes_copied, 1);
									bytes_copied += 1;
								}

								regAlloc.release(dest_reg);

								FLASH_LOG_FORMAT(Codegen, Debug,
												 "Struct copy complete: copied {} bytes", bytes_copied);

								// Both Win64 and SysV require the hidden return-slot pointer in
								// RAX so callers that forward aggregates observe a valid source.
								spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
								emitMovFromFrame(X64Register::RAX, return_slot_param_offset);
							}
						} else if (is_float_return) {
								// Load floating-point value into XMM0
							bool is_float = (ret_op.return_size == 32);
							spillAndInvalidateRegisterForManualOverwrite(X64Register::XMM0);
							emitFloatMovFromFrame(X64Register::XMM0, var_offset, is_float);
						} else {
							emitIntegerOrAggregateReturnValue(
								ret_op.return_type_index, SizeInBits{var_size}, var_offset, std::nullopt);
						}
					}
				} else {
					if (!var_name_handle.isValid()) {
						throw InternalError("Return local id has no frame slot");
					}
					const bool is_float_return = currentFunctionReturnsFloatingPointInXmm0();
					if (current_function_returns_reference_) {
						spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
						uint32_t reloc_offset = emitLeaRipRelative(X64Register::RAX);
						pending_global_relocations_.push_back({reloc_offset, var_name_handle, IMAGE_REL_AMD64_REL32});
						regAlloc.flushSingleDirtyRegister(X64Register::RAX);
					} else if (is_float_return) {
						const bool is_float = (ret_op.return_size == 32);
						spillAndInvalidateRegisterForManualOverwrite(X64Register::XMM0);
						uint32_t reloc_offset = emitFloatMovRipRelative(X64Register::XMM0, is_float);
						pending_global_relocations_.push_back({reloc_offset, var_name_handle, IMAGE_REL_AMD64_REL32});
					} else {
						spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
						uint32_t reloc_offset = emitMovRipRelative(X64Register::RAX, ret_op.return_size);
						pending_global_relocations_.push_back({reloc_offset, var_name_handle, IMAGE_REL_AMD64_REL32});
						regAlloc.flushSingleDirtyRegister(X64Register::RAX);
					}
				}
			} else if (std::holds_alternative<double>(ret_val)) {
					// Floating point return in XMM0
				double returnValue = std::get<double>(ret_val);

					// Determine if this is float or double based on return_size
				bool is_float = (ret_op.return_size == 32);

					// We need a temporary location on the stack to load from
					// Use the shadow space / spill area at the end of the frame
					// This is safe because we're about to return
				int literal_offset = -8; // Use first slot in shadow space

					// Store the literal bits to the stack via RAX
				uint64_t bits;
				if (is_float) {
					float float_val = static_cast<float>(returnValue);
					std::memcpy(&bits, &float_val, sizeof(float));
				} else {
					std::memcpy(&bits, &returnValue, sizeof(double));
				}

					// mov rax, immediate64
				spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);
				textSectionData.push_back(0x48);
				textSectionData.push_back(0xB8);
				for (int i = 0; i < 8; ++i) {
					textSectionData.push_back(static_cast<uint8_t>(bits & 0xFF));
					bits >>= 8;
				}

					// mov [rbp + offset], rax (store to stack - 64-bit)
				emitMovToFrameSized(
					SizedRegister{X64Register::RAX, 64, false},	// source: 64-bit register
					SizedStackSlot{literal_offset, 64, false}  // dest: 64-bit for float bits
				);

					// Load from stack to XMM0
					// movss/movsd xmm0, [rbp + offset]
				spillAndInvalidateRegisterForManualOverwrite(X64Register::XMM0);
				emitFloatMovFromFrame(X64Register::XMM0, literal_offset, is_float);
			}
		}
	}

	if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
		if (g_enable_exceptions && in_catch_funclet_) {
			if (currentFunctionHasCatchParentReturnValue()) {
				emitSavePendingCatchParentReturnValue();
				regAlloc.invalidateRegister(currentFunctionReturnsFloatingPointInXmm0() ? X64Register::XMM0 : X64Register::RAX);
			}

			flushAllDirtyRegisters();
			catch_has_pending_parent_return_ = true;

			int32_t catch_return_slot = ensureCatchFuncletReturnSlot();
			int32_t catch_return_flag_slot = ensureCatchFuncletReturnFlagSlot();
			emitMovImm32(X64Register::RCX, 1);
			emitMovToFrame(X64Register::RCX, catch_return_flag_slot, 64);

			if (current_catch_continuation_label_.isValid()) {
				bool has_enclosing_catch_funclet = false;
				for (auto it = catch_codegen_context_stack_.rbegin(); it != catch_codegen_context_stack_.rend(); ++it) {
					if (it->in_catch_funclet) {
						has_enclosing_catch_funclet = true;
						break;
					}
				}

				if (has_enclosing_catch_funclet) {
					StringHandle catch_return_bridge_label = current_catch_continuation_label_;
					auto continuation_label_it = label_positions_.find(current_catch_continuation_label_);
					if (continuation_label_it != label_positions_.end()) {
						uint32_t continuation_branch_patch = continuation_label_it->second + 1;
						for (const auto& pending_branch : pending_branches_) {
							if (pending_branch.patch_position == continuation_branch_patch) {
								catch_return_bridge_label = pending_branch.target_label;
								break;
							}
						}
					}

					auto bridge_it = catch_return_bridges_.find(catch_return_bridge_label);
					if (bridge_it == catch_return_bridges_.end()) {
						CatchReturnBridge bridge{
							.return_slot_offset = catch_return_slot,
							.flag_slot_offset = catch_return_flag_slot,
						};
						catch_return_bridges_.emplace(catch_return_bridge_label, bridge);
					}
					emitLeaLabelAddress(X64Register::RAX, current_catch_continuation_label_);
				} else {
					StringHandle fixup_handle = getOrCreateCatchContinuationFixupLabel(current_catch_continuation_label_);
					emitLeaLabelAddress(X64Register::RAX, fixup_handle);
				}
			} else {
				emitXorRegReg(X64Register::RAX);
			}

			emitAddRSP(32);
			emitPopReg(X64Register::RBP);
			textSectionData.push_back(0xC3);
			return;
		}
	}

		// MSVC-style epilogue
		//int32_t total_stack_space = variable_scopes.back().scope_stack_space;

		// Always generate epilogue since we always generate prologue.
		// When RBP was dynamically realigned, restore through the fixed allocation size
		// (MSVC: add rsp, N; pop rbp) instead of mov rsp, rbp.
	if (current_function_realigns_rbp_) {
		realign_epilogue_add_rsp_patches_.push_back(static_cast<uint32_t>(textSectionData.size()));
		textSectionData.push_back(0x48); // REX.W
		textSectionData.push_back(0x81); // ADD r/m64, imm32
		textSectionData.push_back(0xC4); // /0 ADD, RSP
		textSectionData.push_back(0x00);
		textSectionData.push_back(0x00);
		textSectionData.push_back(0x00);
		textSectionData.push_back(0x00);
	} else {
			// mov rsp, rbp (restore stack pointer)
		textSectionData.push_back(0x48);
		textSectionData.push_back(0x89);
		textSectionData.push_back(0xEC);
	}

		// pop rbp (restore caller's base pointer)
	textSectionData.push_back(0x5D);

		// Track CFI: Wrap epilogue in remember/restore state to handle early returns.
		// Without this, the POP_RBP CFI would affect subsequent code in the function
		// (e.g., throw statements after an if-return), making the unwinder think the
		// frame is gone when it's still active.
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			// Save CFI state before epilogue
		current_function_cfi_.push_back({ElfFileWriter::CFIInstruction::REMEMBER_STATE,
										 static_cast<uint32_t>(textSectionData.size() - current_function_offset_ - 4), // before mov rsp,rbp
										 0});
			// After pop rbp, CFA = RSP+8 (back to call site state)
		current_function_cfi_.push_back({ElfFileWriter::CFIInstruction::POP_RBP,
										 static_cast<uint32_t>(textSectionData.size() - current_function_offset_),
										 0});
	}

		// ret (return to caller)
	textSectionData.push_back(0xC3);

		// Track CFI: Restore state after ret so subsequent code has correct frame info
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
		current_function_cfi_.push_back({ElfFileWriter::CFIInstruction::RESTORE_STATE,
										 static_cast<uint32_t>(textSectionData.size() - current_function_offset_),
										 0});
	}

		// NOTE: We do NOT pop variable_scopes here because there may be multiple
		// return statements in a function (e.g., early returns in if statements).
		// The scope will be popped when we finish processing the entire function.
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleStackAlloc(const IrInstruction& instruction) {
	const StackAllocOp& op = instruction.getTypedPayload<StackAllocOp>();
	const auto* temp = std::get_if<TempVar>(&op.result);
	if (temp == nullptr || op.size_in_bits.value <= 0) {
		throw InternalError("StackAlloc requires sized numeric temporary storage");
	}
	getStackOffsetFromTempVar(*temp, op.size_in_bits.value);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleBinaryArithmetic(const IrInstruction& instruction, uint8_t opcode, const char* description) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, description);
	emitBinaryOpInstruction(opcode, ctx.rhs_physical_reg, ctx.result_physical_reg, ctx.operand_size_in_bits);
	storeArithmeticResult(ctx);
	if (ctx.rhs_physical_reg != ctx.result_physical_reg) {
		regAlloc.release(ctx.rhs_physical_reg);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::reserveDivisionFixedRegisters() {
	flushAllDirtyRegisters();

	regAlloc.release(X64Register::RAX);
	regAlloc.allocateSpecific(X64Register::RAX, INT_MIN);

	regAlloc.release(X64Register::RDX);
	regAlloc.allocateSpecific(X64Register::RDX, INT_MIN);
}

template <class TWriterClass>
X64Register IrToObjConverter<TWriterClass>::allocateDivisionScratchRegister(X64Register avoid1, X64Register avoid2, X64Register avoid3) {
	static constexpr std::array<X64Register, 5> candidates = {
		X64Register::RCX,
		X64Register::R8,
		X64Register::R9,
		X64Register::R10,
		X64Register::R11,
	};

	for (X64Register candidate : candidates) {
		if (candidate == avoid1 || candidate == avoid2 || candidate == avoid3) {
			continue;
		}

		regAlloc.release(candidate);
		regAlloc.allocateSpecific(candidate, INT_MIN);
		return candidate;
	}

	throw InternalError("No scratch register available for division");
}

template <class TWriterClass>
X64Register IrToObjConverter<TWriterClass>::preserveDivisorAcrossRaxMove(X64Register divisor_reg, X64Register result_reg, int operand_size_in_bits) {
	if (divisor_reg != X64Register::RAX) {
		return divisor_reg;
	}

	X64Register scratch_reg = allocateDivisionScratchRegister(X64Register::RAX, X64Register::RDX, result_reg);
	auto movDivisor = regAlloc.get_reg_reg_move_op_code(scratch_reg, divisor_reg, operand_size_in_bits / 8);
	textSectionData.insert(textSectionData.end(), movDivisor.op_codes.begin(), movDivisor.op_codes.begin() + movDivisor.size_in_bytes);
	return scratch_reg;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleAdd(const IrInstruction& instruction) {
	handleBinaryArithmetic(instruction, 0x01, "addition"); // ADD dst, src
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleSubtract(const IrInstruction& instruction) {
	handleBinaryArithmetic(instruction, 0x29, "subtraction"); // SUB dst, src
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleMultiply(const IrInstruction& instruction) {
		// Setup and load operands
	auto ctx = setupAndLoadArithmeticOperation(instruction, "multiplication");

		// Perform the multiplication operation: IMUL dst, src (opcode 0x0F 0xAF)
		// Determine if we need a REX prefix
	bool needs_rex = (ctx.operand_size_in_bits == 64);
	uint8_t rex_prefix = (ctx.operand_size_in_bits == 64) ? 0x48 : 0x40;

		// Check if registers need REX extensions
	if (static_cast<uint8_t>(ctx.result_physical_reg) >= 8) {
		rex_prefix |= 0x04; // Set REX.R for result_physical_reg (reg field)
		needs_rex = true;
	}
	if (static_cast<uint8_t>(ctx.rhs_physical_reg) >= 8) {
		rex_prefix |= 0x01; // Set REX.B for rhs_physical_reg (rm field)
		needs_rex = true;
	}

		// Build ModR/M byte
	uint8_t modrm_byte = 0xC0 | ((static_cast<uint8_t>(ctx.result_physical_reg) & 0x07) << 3) | (static_cast<uint8_t>(ctx.rhs_physical_reg) & 0x07);

		// Emit the instruction (IMUL is a two-byte opcode: 0x0F 0xAF)
	if (needs_rex) {
		textSectionData.push_back(rex_prefix);
	}
	textSectionData.push_back(0x0F);
	textSectionData.push_back(0xAF);
	textSectionData.push_back(modrm_byte);

		// Store the result to the appropriate destination
	storeArithmeticResult(ctx);

		// Release the RHS register (we're done with it)
	if (ctx.rhs_physical_reg != ctx.result_physical_reg) {
		regAlloc.release(ctx.rhs_physical_reg);
	}
		// Note: Do NOT release result_physical_reg here - it may be holding a temp variable
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleDivide(const IrInstruction& instruction) {
	reserveDivisionFixedRegisters();

		// Setup and load operands
	auto ctx = setupAndLoadArithmeticOperation(instruction, "division");
	X64Register divisor_reg = preserveDivisorAcrossRaxMove(ctx.rhs_physical_reg, ctx.result_physical_reg, ctx.result_value.size_in_bits.value);

		// Division requires special handling: dividend must be in RAX
		// Move result_physical_reg to RAX (dividend must be in RAX for idiv)
	auto movResultToRax = regAlloc.get_reg_reg_move_op_code(X64Register::RAX, ctx.result_physical_reg, ctx.result_value.size_in_bits.value / 8);
	textSectionData.insert(textSectionData.end(), movResultToRax.op_codes.begin(), movResultToRax.op_codes.begin() + movResultToRax.size_in_bytes);

		// Sign extend RAX into RDX:RAX (CQO for 64-bit)
	if (ctx.result_value.size_in_bits.value == 64) {
			// CQO - sign extend RAX into RDX:RAX (fills RDX with 0 or -1)
		std::array<uint8_t, 2> cqoInst = {0x48, 0x99}; // REX.W + CQO
		textSectionData.insert(textSectionData.end(), cqoInst.begin(), cqoInst.end());
	} else {
			// CDQ - sign extend EAX into EDX:EAX (for 32-bit)
		std::array<uint8_t, 1> cdqInst = {0x99};
		textSectionData.insert(textSectionData.end(), cdqInst.begin(), cdqInst.end());
	}

		// idiv divisor_reg
	uint8_t rex = 0x40; // Base REX prefix
	if (ctx.result_value.size_in_bits.value == 64) {
		rex |= 0x08; // Set REX.W for 64-bit operation
	}

		// Check if we need REX.B for the divisor register
	if (static_cast<uint8_t>(divisor_reg) >= static_cast<uint8_t>(X64Register::R8)) {
		rex |= 0x01; // Set REX.B
	}

	std::array<uint8_t, 3> divInst = {
		rex,
		0xF7,  // Opcode for IDIV
		static_cast<uint8_t>(0xF8 + (static_cast<uint8_t>(divisor_reg) & 0x07))	// ModR/M: 11 111 reg (opcode extension 7 for IDIV)
	};
	textSectionData.insert(textSectionData.end(), divInst.begin(), divInst.end());

		// Store the result from RAX (quotient) to the appropriate destination
	storeArithmeticResult(ctx, X64Register::RAX);

	regAlloc.release(divisor_reg);
	regAlloc.release(X64Register::RDX);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::relocateLhsOutOfRCX(ArithmeticOperationContext& ctx) {
		// If the LHS operand is in RCX, we must move it elsewhere before overwriting
		// RCX with the shift count, otherwise the shift operates on the count itself.
	if (ctx.result_physical_reg != X64Register::RCX)
		return;
		// Flush all dirty registers before allocating, so that
		// allocateRegisterWithSpilling cannot evict a dirty value from its
		// physical register while looking for a spill candidate.  Without this
		// flush the RHS could be silently spilled, and the subsequent MOV from
		// the old physical register would read garbage.
	regAlloc.flushAllDirtyRegisters([this](X64Register reg, int32_t stackVariableOffset, int reg_size_in_bits) {
		if (stackVariableOffset < variable_scopes.back().scope_stack_space) {
			variable_scopes.back().scope_stack_space = stackVariableOffset;
		}
		emitMovToFrameSized(
			SizedRegister{reg, 64, false},
			SizedStackSlot{stackVariableOffset, reg_size_in_bits, false});
	});
		// Exclude both RCX (about to be overwritten with shift count) and the RHS
		// register (holds the shift count value) so the allocator cannot pick either.
	X64Register lhs_tmp = allocateRegisterWithSpilling(X64Register::RCX, ctx.rhs_physical_reg);
	emitMovRegToReg(X64Register::RCX, lhs_tmp, ctx.result_value.size_in_bits.value);
	regAlloc.release(X64Register::RCX);
	ctx.result_physical_reg = lhs_tmp;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleShiftLeft(const IrInstruction& instruction) {
		// Setup and load operands
	auto ctx = setupAndLoadArithmeticOperation(instruction, "shift left");

		// Save original result register identity before ensureNotInRCX may change it.
		// If both operands resolved to the same register (RCX) and ensureNotInRCX moves
		// the LHS away, ctx.rhs_physical_reg still points at RCX (already released).
		// The final release must be skipped in that case to avoid a double-release.
	X64Register original_result_reg = ctx.result_physical_reg;

		// If the LHS is in RCX, save it before loading the shift count there.
	relocateLhsOutOfRCX(ctx);

		// Shift operations require the shift count to be in CL (lower 8 bits of RCX)
	emitMovRegToReg(ctx.rhs_physical_reg, X64Register::RCX, ctx.result_value.size_in_bits.value);

		// Perform the shift left operation: shl r/m, cl
	emitOpcodeExtInstruction(0xD3, X64OpcodeExtension::SHL, ctx.result_physical_reg, ctx.result_value.size_in_bits.value);

		// Store the result to the appropriate destination
	storeArithmeticResult(ctx);
	if (ctx.rhs_physical_reg != ctx.result_physical_reg && ctx.rhs_physical_reg != original_result_reg) {
		regAlloc.release(ctx.rhs_physical_reg);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleShiftRight(const IrInstruction& instruction) {
		// Setup and load operands
	auto ctx = setupAndLoadArithmeticOperation(instruction, "shift right");

		// Save original result register before relocateLhsOutOfRCX may change it (double-release guard).
	X64Register original_result_reg = ctx.result_physical_reg;

		// If the LHS is in RCX, save it before loading the shift count there.
	relocateLhsOutOfRCX(ctx);

		// Shift operations require the shift count to be in CL (lower 8 bits of RCX)
	emitMovRegToReg(ctx.rhs_physical_reg, X64Register::RCX, ctx.result_value.size_in_bits.value);

		// Perform the shift right operation: sar r/m, cl (arithmetic right shift)
		// Note: Using SAR (arithmetic) instead of SHR (logical) to preserve sign for signed integers
	emitOpcodeExtInstruction(0xD3, X64OpcodeExtension::SAR, ctx.result_physical_reg, ctx.result_value.size_in_bits.value);

		// Store the result to the appropriate destination
	storeArithmeticResult(ctx);
	if (ctx.rhs_physical_reg != ctx.result_physical_reg && ctx.rhs_physical_reg != original_result_reg) {
		regAlloc.release(ctx.rhs_physical_reg);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleUnsignedDivide(const IrInstruction& instruction) {
	reserveDivisionFixedRegisters();

		// Setup and load operands
	auto ctx = setupAndLoadArithmeticOperation(instruction, "unsigned division");
	X64Register divisor_reg = preserveDivisorAcrossRaxMove(ctx.rhs_physical_reg, ctx.result_physical_reg, ctx.result_value.size_in_bits.value);

		// Division requires special handling: dividend must be in RAX
		// Move result_physical_reg to RAX (dividend must be in RAX for div)
	auto movResultToRax = regAlloc.get_reg_reg_move_op_code(X64Register::RAX, ctx.result_physical_reg, ctx.result_value.size_in_bits.value / 8);
	textSectionData.insert(textSectionData.end(), movResultToRax.op_codes.begin(), movResultToRax.op_codes.begin() + movResultToRax.size_in_bytes);

		// xor edx, edx - clear upper 32 bits of dividend for unsigned division
	std::array<uint8_t, 2> xorEdxInst = {0x31, 0xD2};
	textSectionData.insert(textSectionData.end(), xorEdxInst.begin(), xorEdxInst.end());

		// div divisor_reg (unsigned division)
	emitOpcodeExtInstruction(0xF7, X64OpcodeExtension::DIV, divisor_reg, ctx.result_value.size_in_bits.value);

		// Store the result from RAX (quotient) to the appropriate destination
	storeArithmeticResult(ctx, X64Register::RAX);

	regAlloc.release(divisor_reg);
	regAlloc.release(X64Register::RDX);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleUnsignedShiftRight(const IrInstruction& instruction) {
		// Setup and load operands
	auto ctx = setupAndLoadArithmeticOperation(instruction, "unsigned shift right");

		// Save original result register before relocateLhsOutOfRCX may change it (double-release guard).
	X64Register original_result_reg = ctx.result_physical_reg;

		// If the LHS is in RCX, save it before loading the shift count there.
	relocateLhsOutOfRCX(ctx);

		// Shift operations require the shift count to be in CL (lower 8 bits of RCX)
	emitMovRegToReg(ctx.rhs_physical_reg, X64Register::RCX, ctx.result_value.size_in_bits.value);

		// Perform the unsigned shift right operation: shr r/m, cl (logical right shift)
		// Note: Using SHR (logical) instead of SAR (arithmetic) for unsigned integers
	emitOpcodeExtInstruction(0xD3, X64OpcodeExtension::SHR, ctx.result_physical_reg, ctx.result_value.size_in_bits.value);

		// Store the result to the appropriate destination
	storeArithmeticResult(ctx);
	if (ctx.rhs_physical_reg != ctx.result_physical_reg && ctx.rhs_physical_reg != original_result_reg) {
		regAlloc.release(ctx.rhs_physical_reg);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleBitwiseArithmetic(const IrInstruction& instruction, uint8_t opcode, const char* description) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, description);
	emitBinaryOpInstruction(opcode, ctx.rhs_physical_reg, ctx.result_physical_reg, ctx.operand_size_in_bits);
	storeArithmeticResult(ctx);
	if (ctx.rhs_physical_reg != ctx.result_physical_reg) {
		regAlloc.release(ctx.rhs_physical_reg);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleBitwiseAnd(const IrInstruction& instruction) {
	handleBitwiseArithmetic(instruction, 0x21, "bitwise AND"); // AND dst, src
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleBitwiseOr(const IrInstruction& instruction) {
	handleBitwiseArithmetic(instruction, 0x09, "bitwise OR"); // OR dst, src
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleBitwiseXor(const IrInstruction& instruction) {
	handleBitwiseArithmetic(instruction, 0x31, "bitwise XOR"); // XOR dst, src
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleModulo(const IrInstruction& instruction) {
	reserveDivisionFixedRegisters();

		// Setup and load operands
	auto ctx = setupAndLoadArithmeticOperation(instruction, "modulo");
	X64Register divisor_reg = preserveDivisorAcrossRaxMove(ctx.rhs_physical_reg, ctx.result_physical_reg, ctx.result_value.size_in_bits.value);

		// For x86-64, modulo is implemented using division
		// idiv instruction computes both quotient (RAX) and remainder (RDX)
		// We need the remainder in RDX

		// Move dividend to RAX (dividend must be in RAX for idiv)
	auto movResultToRax = regAlloc.get_reg_reg_move_op_code(X64Register::RAX, ctx.result_physical_reg, ctx.result_value.size_in_bits.value / 8);
	textSectionData.insert(textSectionData.end(), movResultToRax.op_codes.begin(), movResultToRax.op_codes.begin() + movResultToRax.size_in_bytes);

		// Release the original result register since we moved its value to RAX
	regAlloc.release(ctx.result_physical_reg);

		// Sign extend RAX into RDX:RAX
	if (ctx.result_value.size_in_bits.value == 64) {
			// CQO - sign extend RAX into RDX:RAX (fills RDX with 0 or -1)
		std::array<uint8_t, 2> cqoInst = {0x48, 0x99}; // REX.W + CQO
		textSectionData.insert(textSectionData.end(), cqoInst.begin(), cqoInst.end());
	} else {
			// CDQ - sign extend EAX into EDX:EAX (for 32-bit)
		std::array<uint8_t, 1> cdqInst = {0x99};
		textSectionData.insert(textSectionData.end(), cdqInst.begin(), cdqInst.end());
	}

		// idiv divisor_reg
	uint8_t rex = 0x40; // Base REX prefix
	if (ctx.result_value.size_in_bits.value == 64) {
		rex |= 0x08; // Set REX.W for 64-bit operation
	}

		// Check if we need REX.B for the divisor register
	if (static_cast<uint8_t>(divisor_reg) >= static_cast<uint8_t>(X64Register::R8)) {
		rex |= 0x01; // Set REX.B
	}

	std::array<uint8_t, 3> divInst = {
		rex,
		0xF7,  // Opcode for IDIV
		static_cast<uint8_t>(0xF8 + (static_cast<uint8_t>(divisor_reg) & 0x07))	// ModR/M: 11 111 reg (opcode extension 7 for IDIV)
	};
	textSectionData.insert(textSectionData.end(), divInst.begin(), divInst.end());

		// Manually store remainder from RDX to the result variable's stack location
		// Don't use storeArithmeticResult because it tries to be too clever with register tracking
	if (std::holds_alternative<StringHandle>(ctx.result_value.value) || std::holds_alternative<LocalVarId>(ctx.result_value.value)) {
		int final_result_offset = getVariableOffsetOrThrow(variableKeyOf(ctx.result_value.value).value(), "handleModulo result");
		emitMovToFrameSized(
			SizedRegister{X64Register::RDX, 64, false},	// source: RDX register
			SizedStackSlot{final_result_offset, ctx.result_value.size_in_bits, ctx.result_value.is_signed}  // dest
		);
	} else if (std::holds_alternative<TempVar>(ctx.result_value.value)) {
		auto res_var_op = std::get<TempVar>(ctx.result_value.value);
		auto res_stack_var_addr = getStackOffsetFromTempVar(res_var_op, ctx.result_value.size_in_bits.value);
		emitMovToFrameSized(
			SizedRegister{X64Register::RDX, 64, false},	// source: RDX register
			SizedStackSlot{res_stack_var_addr, ctx.result_value.size_in_bits, ctx.result_value.is_signed}  // dest
		);
	}

	regAlloc.release(divisor_reg);
	regAlloc.release(X64Register::RDX);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleUnsignedModulo(const IrInstruction& instruction) {
	reserveDivisionFixedRegisters();

		// Setup and load operands
	auto ctx = setupAndLoadArithmeticOperation(instruction, "unsigned modulo");
	X64Register divisor_reg = preserveDivisorAcrossRaxMove(ctx.rhs_physical_reg, ctx.result_physical_reg, ctx.result_value.size_in_bits.value);

		// Unsigned modulo via DIV: quotient→RAX, remainder→RDX.
		// Move dividend to RAX.
	auto movResultToRax = regAlloc.get_reg_reg_move_op_code(X64Register::RAX, ctx.result_physical_reg, ctx.result_value.size_in_bits.value / 8);
	textSectionData.insert(textSectionData.end(), movResultToRax.op_codes.begin(), movResultToRax.op_codes.begin() + movResultToRax.size_in_bytes);

		// Release the original result register since we moved its value to RAX
	regAlloc.release(ctx.result_physical_reg);

		// Zero-extend: xor edx, edx  (RDX must be 0 before DIV, not sign-extended)
	std::array<uint8_t, 2> xorEdxInst = {0x31, 0xD2};
	textSectionData.insert(textSectionData.end(), xorEdxInst.begin(), xorEdxInst.end());

		// div divisor_reg (unsigned division; F7 /6)
	emitOpcodeExtInstruction(0xF7, X64OpcodeExtension::DIV, divisor_reg, ctx.result_value.size_in_bits.value);

		// Store remainder from RDX to the result variable's stack location.
	if (std::holds_alternative<StringHandle>(ctx.result_value.value) || std::holds_alternative<LocalVarId>(ctx.result_value.value)) {
		int final_result_offset = getVariableOffsetOrThrow(variableKeyOf(ctx.result_value.value).value(), "handleUnsignedModulo result");
		emitMovToFrameSized(
			SizedRegister{X64Register::RDX, 64, false},
			SizedStackSlot{final_result_offset, ctx.result_value.size_in_bits, false});
	} else if (const auto* tv = std::get_if<TempVar>(&ctx.result_value.value)) {
		auto res_stack_var_addr = getStackOffsetFromTempVar(*tv, ctx.result_value.size_in_bits.value);
		emitMovToFrameSized(
			SizedRegister{X64Register::RDX, 64, false},
			SizedStackSlot{res_stack_var_addr, ctx.result_value.size_in_bits, false});
	}

	regAlloc.release(divisor_reg);
	regAlloc.release(X64Register::RDX);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleEqual(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "equal comparison");
	emitComparisonInstruction(ctx, 0x94); // SETE
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleNotEqual(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "not equal comparison");
	emitComparisonInstruction(ctx, 0x95); // SETNE
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleLessThan(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "less than comparison");
	emitComparisonInstruction(ctx, 0x9C); // SETL
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleLessEqual(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "less than or equal comparison");
	emitComparisonInstruction(ctx, 0x9E); // SETLE
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleGreaterThan(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "greater than comparison");
	emitComparisonInstruction(ctx, 0x9F); // SETG
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleGreaterEqual(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "greater than or equal comparison");
	emitComparisonInstruction(ctx, 0x9D); // SETGE
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleUnsignedLessThan(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "unsigned less than comparison");
	emitComparisonInstruction(ctx, 0x92); // SETB
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleUnsignedLessEqual(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "unsigned less than or equal comparison");
	emitComparisonInstruction(ctx, 0x96); // SETBE
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleUnsignedGreaterThan(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "unsigned greater than comparison");
	emitComparisonInstruction(ctx, 0x97); // SETA
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleUnsignedGreaterEqual(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "unsigned greater than or equal comparison");
	emitComparisonInstruction(ctx, 0x93); // SETAE
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleLogicalAnd(const IrInstruction& instruction) {
		// Setup and load operands
	auto ctx = setupAndLoadArithmeticOperation(instruction, "logical AND");

		// For logical AND, we need to implement short-circuit evaluation
		// For now, implement as bitwise AND on boolean values
	auto encoding = encodeRegToRegInstruction(ctx.rhs_physical_reg, ctx.result_physical_reg);
	std::array<uint8_t, 3> andInst = {encoding.rex_prefix, 0x21, encoding.modrm_byte};
	logAsmEmit("handleLogicalAnd AND", andInst.data(), andInst.size());
	textSectionData.insert(textSectionData.end(), andInst.begin(), andInst.end());

		// Store the result to the appropriate destination
	storeArithmeticResult(ctx);
	if (ctx.rhs_physical_reg != ctx.result_physical_reg) {
		regAlloc.release(ctx.rhs_physical_reg);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleLogicalOr(const IrInstruction& instruction) {
		// Setup and load operands
	auto ctx = setupAndLoadArithmeticOperation(instruction, "logical OR");

		// For logical OR, we need to implement short-circuit evaluation
		// For now, implement as bitwise OR on boolean values
	auto encoding = encodeRegToRegInstruction(ctx.rhs_physical_reg, ctx.result_physical_reg);
	std::array<uint8_t, 3> orInst = {encoding.rex_prefix, 0x09, encoding.modrm_byte};
	textSectionData.insert(textSectionData.end(), orInst.begin(), orInst.end());

		// Store the result to the appropriate destination
	storeArithmeticResult(ctx);
	if (ctx.rhs_physical_reg != ctx.result_physical_reg) {
		regAlloc.release(ctx.rhs_physical_reg);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleLogicalNot(const IrInstruction& instruction) {
	handleUnaryOperation(instruction, UnaryOperation::LogicalNot);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleBitwiseNot(const IrInstruction& instruction) {
	handleUnaryOperation(instruction, UnaryOperation::BitwiseNot);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleNegate(const IrInstruction& instruction) {
	handleUnaryOperation(instruction, UnaryOperation::Negate);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::storeUnaryResult(const IrOperand& result_operand, X64Register result_physical_reg, int size_in_bits) {
	if (std::holds_alternative<TempVar>(result_operand)) {
		auto result_var = std::get<TempVar>(result_operand);
		auto result_stack_var_addr = getStackOffsetFromTempVar(result_var);
		if (auto res_reg = regAlloc.tryGetStackVariableRegister(result_stack_var_addr); res_reg.has_value()) {
			if (res_reg != result_physical_reg) {
				auto moveOp = regAlloc.get_reg_reg_move_op_code(res_reg.value(), result_physical_reg, size_in_bits / 8);
				textSectionData.insert(textSectionData.end(), moveOp.op_codes.begin(), moveOp.op_codes.begin() + moveOp.size_in_bytes);
			}
		} else {
			emitMovToFrameSized(
				SizedRegister{result_physical_reg, size_in_bits, false},
				SizedStackSlot{result_stack_var_addr, size_in_bits, false});
		}
	} else if (std::holds_alternative<StringHandle>(result_operand) || std::holds_alternative<LocalVarId>(result_operand)) {
		const VariableInfo* var_id = findVariableInfo(variableKeyOf(result_operand).value());
		if (var_id != nullptr) {
			emitMovToFrameSized(
				SizedRegister{result_physical_reg, size_in_bits, false},
				SizedStackSlot{var_id->offset, size_in_bits, false});
		}
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleFloatAdd(const IrInstruction& instruction) {
		// Setup and load operands
	auto ctx = setupAndLoadArithmeticOperation(instruction, "floating-point addition");

		// Use SSE addss (scalar single-precision) or addsd (scalar double-precision)
		// Now properly handles XMM8-XMM15 registers with REX prefix
	if (ctx.result_value.effectiveIrType() == IrType::Float) {
			// addss xmm_dst, xmm_src (F3 [REX] 0F 58 /r)
		auto inst = generateSSEInstruction(0xF3, 0x0F, 0x58, ctx.result_physical_reg, ctx.rhs_physical_reg);
		textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
	} else if (ctx.result_value.effectiveIrType() == IrType::Double) {
			// addsd xmm_dst, xmm_src (F2 [REX] 0F 58 /r)
		auto inst = generateSSEInstruction(0xF2, 0x0F, 0x58, ctx.result_physical_reg, ctx.rhs_physical_reg);
		textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
	}

		// Store the result to the appropriate destination
	storeArithmeticResult(ctx);
	if (ctx.rhs_physical_reg != ctx.result_physical_reg) {
		regAlloc.release(ctx.rhs_physical_reg);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleFloatSubtract(const IrInstruction& instruction) {
		// Setup and load operands
	auto ctx = setupAndLoadArithmeticOperation(instruction, "floating-point subtraction");

		// Use SSE subss (scalar single-precision) or subsd (scalar double-precision)
		// Now properly handles XMM8-XMM15 registers with REX prefix
	if (ctx.result_value.effectiveIrType() == IrType::Float) {
			// subss xmm_dst, xmm_src (F3 [REX] 0F 5C /r)
		auto inst = generateSSEInstruction(0xF3, 0x0F, 0x5C, ctx.result_physical_reg, ctx.rhs_physical_reg);
		textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
	} else if (ctx.result_value.effectiveIrType() == IrType::Double) {
			// subsd xmm_dst, xmm_src (F2 [REX] 0F 5C /r)
		auto inst = generateSSEInstruction(0xF2, 0x0F, 0x5C, ctx.result_physical_reg, ctx.rhs_physical_reg);
		textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
	}

		// Store the result to the appropriate destination
	storeArithmeticResult(ctx);
	if (ctx.rhs_physical_reg != ctx.result_physical_reg) {
		regAlloc.release(ctx.rhs_physical_reg);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleFloatMultiply(const IrInstruction& instruction) {
		// Setup and load operands
	auto ctx = setupAndLoadArithmeticOperation(instruction, "floating-point multiplication");

		// Use SSE mulss (scalar single-precision) or mulsd (scalar double-precision)
		// Now properly handles XMM8-XMM15 registers with REX prefix
	if (ctx.result_value.effectiveIrType() == IrType::Float) {
			// mulss xmm_dst, xmm_src (F3 [REX] 0F 59 /r)
		auto inst = generateSSEInstruction(0xF3, 0x0F, 0x59, ctx.result_physical_reg, ctx.rhs_physical_reg);
		textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
	} else if (ctx.result_value.effectiveIrType() == IrType::Double) {
			// mulsd xmm_dst, xmm_src (F2 [REX] 0F 59 /r)
		auto inst = generateSSEInstruction(0xF2, 0x0F, 0x59, ctx.result_physical_reg, ctx.rhs_physical_reg);
		textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
	}

	if (ctx.rhs_physical_reg != ctx.result_physical_reg) {
		regAlloc.release(ctx.rhs_physical_reg);
	}

		// Store the result to the appropriate destination
	storeArithmeticResult(ctx);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleFloatDivide(const IrInstruction& instruction) {
		// Setup and load operands
	auto ctx = setupAndLoadArithmeticOperation(instruction, "floating-point division");

		// Use SSE divss (scalar single-precision) or divsd (scalar double-precision)
		// Now properly handles XMM8-XMM15 registers with REX prefix
	if (ctx.result_value.effectiveIrType() == IrType::Float) {
			// divss xmm_dst, xmm_src (F3 [REX] 0F 5E /r)
		auto inst = generateSSEInstruction(0xF3, 0x0F, 0x5E, ctx.result_physical_reg, ctx.rhs_physical_reg);
		textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
	} else if (ctx.result_value.effectiveIrType() == IrType::Double) {
			// divsd xmm_dst, xmm_src (F2 [REX] 0F 5E /r)
		auto inst = generateSSEInstruction(0xF2, 0x0F, 0x5E, ctx.result_physical_reg, ctx.rhs_physical_reg);
		textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
	}

	if (ctx.rhs_physical_reg != ctx.result_physical_reg) {
		regAlloc.release(ctx.rhs_physical_reg);
	}

		// Store the result to the appropriate destination
	storeArithmeticResult(ctx);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleFloatEqual(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "floating-point equal comparison");
	emitFloatComparisonInstruction(ctx, 0x94); // SETE
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleFloatNotEqual(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "floating-point not equal comparison");

	// IEEE/C++ `!=` is true for unordered comparisons too. Combine SETNE with
	// SETP (unordered) via OR to implement that behavior.
	if (ctx.operand_type == TypeCategory::Float) {
		auto inst = generateSSEInstructionNoPrefix(0x0F, 0x2F, ctx.result_physical_reg, ctx.rhs_physical_reg);
		textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
	} else if (ctx.operand_type == TypeCategory::Double) {
		auto inst = generateSSEInstructionDouble(0x0F, 0x2F, ctx.result_physical_reg, ctx.rhs_physical_reg);
		textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
	}

	X64Register bool_reg = allocateRegisterWithSpilling();
	uint8_t bool_setcc_rex = (static_cast<uint8_t>(bool_reg) >= 8) ? REX_B : REX_BASE;
	textSectionData.push_back(bool_setcc_rex);
	std::array<uint8_t, 3> setne_inst = {0x0F, 0x95, static_cast<uint8_t>(0xC0 + (static_cast<uint8_t>(bool_reg) & 0x07))};
	textSectionData.insert(textSectionData.end(), setne_inst.begin(), setne_inst.end());
	auto bool_movzx = encodeRegToRegInstruction(bool_reg, bool_reg);
	std::array<uint8_t, 4> movzx_bool_inst = {bool_movzx.rex_prefix, 0x0F, 0xB6, bool_movzx.modrm_byte};
	textSectionData.insert(textSectionData.end(), movzx_bool_inst.begin(), movzx_bool_inst.end());

	X64Register unordered_reg = allocateRegisterWithSpilling(bool_reg);
	uint8_t unordered_setcc_rex = (static_cast<uint8_t>(unordered_reg) >= 8) ? REX_B : REX_BASE;
	textSectionData.push_back(unordered_setcc_rex);
	std::array<uint8_t, 3> setp_inst = {0x0F, 0x9A, static_cast<uint8_t>(0xC0 + (static_cast<uint8_t>(unordered_reg) & 0x07))};
	textSectionData.insert(textSectionData.end(), setp_inst.begin(), setp_inst.end());
	auto unordered_movzx = encodeRegToRegInstruction(unordered_reg, unordered_reg);
	std::array<uint8_t, 4> movzx_unordered_inst = {unordered_movzx.rex_prefix, 0x0F, 0xB6, unordered_movzx.modrm_byte};
	textSectionData.insert(textSectionData.end(), movzx_unordered_inst.begin(), movzx_unordered_inst.end());

	emitBinaryOpInstruction(0x09, unordered_reg, bool_reg, 64);
	regAlloc.release(unordered_reg);

	ctx.result_value.setType(TypeCategory::Bool);
	ctx.result_value.size_in_bits = SizeInBits{8};
	ctx.result_physical_reg = bool_reg;
	storeArithmeticResult(ctx);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleFloatLessThan(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "floating-point less than comparison");
	emitFloatComparisonInstruction(ctx, 0x92); // SETB
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleFloatLessEqual(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "floating-point less than or equal comparison");
	emitFloatComparisonInstruction(ctx, 0x96); // SETBE
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleFloatGreaterThan(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "floating-point greater than comparison");
	emitFloatComparisonInstruction(ctx, 0x97); // SETA
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleFloatGreaterEqual(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "floating-point greater than or equal comparison");
	emitFloatComparisonInstruction(ctx, 0x93); // SETAE
}

template <class TWriterClass>
X64Register IrToObjConverter<TWriterClass>::loadFromIndirectStorage(int32_t stack_offset, const typename IrToObjConverter<TWriterClass>::IndirectStorageInfo& ref_info) {
	X64Register reg = allocateRegisterWithSpilling();
	if (shouldImplicitlyDeref(ref_info)) {
		loadValueFromReferenceSlot(stack_offset, ref_info, reg);
	} else {
			// Address-only value: load the pointer itself without dereferencing
		emitPtrMovFromFrame(reg, stack_offset);
	}
	return reg;
}

template <class TWriterClass>
X64Register IrToObjConverter<TWriterClass>::loadOperandIntoRegister(const IrInstruction& instruction, size_t operand_index) {
	X64Register reg = X64Register::Count;

	if (instruction.isOperandType<TempVar>(operand_index)) {
		auto temp = instruction.getOperandAs<TempVar>(operand_index);
		auto stack_addr = getStackOffsetFromTempVar(temp);
		if (auto ref_info = getIndirectStackInfo(stack_addr); ref_info.has_value()) {
			return loadFromIndirectStorage(stack_addr, ref_info.value());
		}
		if (auto reg_opt = regAlloc.tryGetStackVariableRegister(stack_addr); reg_opt.has_value()) {
			reg = reg_opt.value();
		} else {
			reg = allocateRegisterWithSpilling();
			emitMovFromFrame(reg, stack_addr);
			regAlloc.flushSingleDirtyRegister(reg);
		}
	} else if (const std::optional<VariableKey> var_key = variableKeyOf(instruction.getOperand(operand_index)); var_key.has_value()) {
		const VariableInfo* var_info = findVariableInfo(*var_key);
		if (var_info != nullptr) {
			if (auto ref_info = getIndirectStackInfo(var_info->offset); ref_info.has_value()) {
				return loadFromIndirectStorage(var_info->offset, ref_info.value());
			}
			if (auto reg_opt = regAlloc.tryGetStackVariableRegister(var_info->offset); reg_opt.has_value()) {
				reg = reg_opt.value();
			} else {
				reg = allocateRegisterWithSpilling();
				emitMovFromFrame(reg, var_info->offset);
				regAlloc.flushSingleDirtyRegister(reg);
			}
		}
	}

	return reg;
}

template <class TWriterClass>
X64Register IrToObjConverter<TWriterClass>::loadTypedValueIntoRegister(const TypedValue& typed_value) {
	X64Register reg = X64Register::Count;
	bool is_signed = isSignedType(typed_value.typeEnum());

	if (std::holds_alternative<TempVar>(typed_value.value)) {
		auto temp = std::get<TempVar>(typed_value.value);
		auto stack_addr = getStackOffsetFromTempVar(temp);
		if (auto ref_info = getIndirectStackInfo(stack_addr); ref_info.has_value()) {
			return loadFromIndirectStorage(stack_addr, ref_info.value());
		}
		if (auto reg_opt = regAlloc.tryGetStackVariableRegister(stack_addr); reg_opt.has_value()) {
			reg = reg_opt.value();
		} else {
			reg = allocateRegisterWithSpilling();
				// Use size-aware loading: source (stack slot) -> destination (64-bit register)
			emitMovFromFrameSized(
				SizedRegister{reg, 64, false},  // dest: 64-bit register
				SizedStackSlot{stack_addr, typed_value.size_in_bits, is_signed}	// source: sized stack slot
			);
			regAlloc.flushSingleDirtyRegister(reg);
		}
	} else if (const std::optional<VariableKey> var_key = variableKeyOf(typed_value.value); var_key.has_value()) {
		const VariableInfo* var_info = findVariableInfo(*var_key);
		if (var_info != nullptr) {
			if (auto ref_info = getIndirectStackInfo(var_info->offset); ref_info.has_value()) {
				return loadFromIndirectStorage(var_info->offset, ref_info.value());
			}
			if (auto reg_opt = regAlloc.tryGetStackVariableRegister(var_info->offset); reg_opt.has_value()) {
				reg = reg_opt.value();
			} else {
				reg = allocateRegisterWithSpilling();
					// Use size-aware loading: source (stack slot) -> destination (64-bit register)
				emitMovFromFrameSized(
					SizedRegister{reg, 64, false},  // dest: 64-bit register
					SizedStackSlot{var_info->offset, typed_value.size_in_bits, is_signed}  // source: sized stack slot
				);
				regAlloc.flushSingleDirtyRegister(reg);
			}
		} else if (const auto* global_name = std::get_if<StringHandle>(&typed_value.value); global_name != nullptr) {
			reg = allocateRegisterWithSpilling();
			const int load_bits = std::max(1, std::min(64, typed_value.size_in_bits.value));
			const uint32_t reloc_offset = emitMovRipRelative(reg, load_bits);
			pending_global_relocations_.push_back({reloc_offset, *global_name, IMAGE_REL_AMD64_REL32});
			regAlloc.flushSingleDirtyRegister(reg);
		}
	} else if (std::holds_alternative<unsigned long long>(typed_value.value)) {
			// Load immediate value
		reg = allocateRegisterWithSpilling();
		unsigned long long imm_value = std::get<unsigned long long>(typed_value.value);
			// MOV reg, immediate (64-bit)
		uint8_t rex = 0x48; // REX.W
		if (static_cast<uint8_t>(reg) >= 8)
			rex |= 0x01; // REX.B
		textSectionData.push_back(rex);
		textSectionData.push_back(0xB8 + (static_cast<uint8_t>(reg) & 0x07)); // MOV reg, imm64
		for (int i = 0; i < 8; ++i) {
			textSectionData.push_back(static_cast<uint8_t>((imm_value >> (i * 8)) & 0xFF));
		}
	}

	return reg;
}

template <class TWriterClass>
const typename IrToObjConverter<TWriterClass>::VariableInfo* IrToObjConverter<TWriterClass>::findVariableInfo(StringHandle name) const {
	for (auto scope_it = variable_scopes.rbegin(); scope_it != variable_scopes.rend(); ++scope_it) {
		auto found = scope_it->variables.find(name);
		if (found != scope_it->variables.end()) {
			return &found->second;
		}
	}
	return nullptr;
}

template <class TWriterClass>
const typename IrToObjConverter<TWriterClass>::VariableInfo* IrToObjConverter<TWriterClass>::findVariableInfo(LocalVarId id) const {
	if (id.value == 0) {
		return nullptr;
	}
	for (auto scope_it = variable_scopes.rbegin(); scope_it != variable_scopes.rend(); ++scope_it) {
		if (id.value <= scope_it->local_slots_by_id.size()) {
			return &scope_it->local_slots_by_id[id.value - 1];
		}
	}
	return nullptr;
}

template <class TWriterClass>
const typename IrToObjConverter<TWriterClass>::VariableInfo* IrToObjConverter<TWriterClass>::findVariableInfo(VariableKey key) const {
	if (const auto* id = std::get_if<LocalVarId>(&key)) {
		return findVariableInfo(*id);
	}
	return findVariableInfo(std::get<StringHandle>(key));
}

template <class TWriterClass>
std::optional<VariableKey> IrToObjConverter<TWriterClass>::variableKeyOf(const IrValue& value) {
	if (const auto* id = std::get_if<LocalVarId>(&value)) {
		return VariableKey{*id};
	}
	if (const auto* name = std::get_if<StringHandle>(&value)) {
		return VariableKey{*name};
	}
	return std::nullopt;
}

template <class TWriterClass>
std::optional<VariableKey> IrToObjConverter<TWriterClass>::variableKeyOf(const IrOperand& operand) {
	if (const auto* id = std::get_if<LocalVarId>(&operand)) {
		return VariableKey{*id};
	}
	if (const auto* name = std::get_if<StringHandle>(&operand)) {
		return VariableKey{*name};
	}
	return std::nullopt;
}

template <class TWriterClass>
std::optional<VariableKey> IrToObjConverter<TWriterClass>::variableKeyOf(const TypedValue& value) {
	return variableKeyOf(value.value);
}

template <class TWriterClass>
std::optional<VariableKey> IrToObjConverter<TWriterClass>::variableKeyOf(const std::variant<StringHandle, TempVar, LocalVarId>& value) {
	if (const auto* id = std::get_if<LocalVarId>(&value)) {
		return VariableKey{*id};
	}
	if (const auto* name = std::get_if<StringHandle>(&value)) {
		return VariableKey{*name};
	}
	return std::nullopt;
}

template <class TWriterClass>
std::optional<int32_t> IrToObjConverter<TWriterClass>::findIdentifierStackOffset(StringHandle name) const {
	const VariableInfo* info = findVariableInfo(name);
	return info ? std::optional<int32_t>(info->offset) : std::nullopt;
}

template <class TWriterClass>
std::optional<int32_t> IrToObjConverter<TWriterClass>::findIdentifierStackOffset(VariableKey key) const {
	const VariableInfo* info = findVariableInfo(key);
	return info ? std::optional<int32_t>(info->offset) : std::nullopt;
}

template <class TWriterClass>
typename IrToObjConverter<TWriterClass>::UnaryOperandLocation IrToObjConverter<TWriterClass>::UnaryOperandLocation::stack(int32_t offset) {
	UnaryOperandLocation loc;
	loc.kind = Kind::Stack;
	loc.stack_offset = offset;
	return loc;
}

template <class TWriterClass>
typename IrToObjConverter<TWriterClass>::UnaryOperandLocation IrToObjConverter<TWriterClass>::UnaryOperandLocation::global(StringHandle name) {
	UnaryOperandLocation loc;
	loc.kind = Kind::Global;
	loc.global_name = name;
	return loc;
}

template <class TWriterClass>
typename IrToObjConverter<TWriterClass>::UnaryOperandLocation IrToObjConverter<TWriterClass>::resolveUnaryOperandLocation(const IrInstruction& instruction, size_t operand_index) {
	if (instruction.isOperandType<TempVar>(operand_index)) {
		auto temp = instruction.getOperandAs<TempVar>(operand_index);
		return UnaryOperandLocation::stack(getStackOffsetFromTempVar(temp));
	}

	if (instruction.isOperandType<LocalVarId>(operand_index)) {
		auto local_id = instruction.getOperandAs<LocalVarId>(operand_index);
		return UnaryOperandLocation::stack(getVariableOffsetOrThrow(local_id, "resolveUnaryOperandLocation"));
	}

	if (instruction.isOperandType<std::string_view>(operand_index)) {
		auto name = instruction.getOperandAs<std::string_view>(operand_index);
		if (auto offset = findIdentifierStackOffset(name); offset.has_value()) {
			return UnaryOperandLocation::stack(offset.value());
		}
		return UnaryOperandLocation::global(StringTable::getOrInternStringHandle(name));
	}

	if (instruction.isOperandType<std::string>(operand_index)) {
		return UnaryOperandLocation::global(StringTable::getOrInternStringHandle(instruction.getOperandAs<std::string>(operand_index)));
	}

	throw InternalError("Unsupported operand type for unary operation");
	return UnaryOperandLocation::stack(0);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::appendRipRelativePlaceholder(StringHandle global_name) {
	uint32_t reloc_offset = static_cast<uint32_t>(textSectionData.size());
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	pending_global_relocations_.push_back({reloc_offset, global_name, IMAGE_REL_AMD64_REL32});
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::loadValueFromStack(int32_t offset, int size_in_bits, X64Register target_reg) {
	OpCodeWithSize load_opcodes;
	switch (size_in_bits) {
	case 64:
	case 32:
		emitMovFromFrameBySize(target_reg, offset, size_in_bits);
		break;
	case 16:
		load_opcodes = generateMovzxFromFrame16(target_reg, offset);
		textSectionData.insert(textSectionData.end(), load_opcodes.op_codes.begin(),
							   load_opcodes.op_codes.begin() + load_opcodes.size_in_bytes);
		break;
	case 8:
		load_opcodes = generateMovzxFromFrame8(target_reg, offset);
		textSectionData.insert(textSectionData.end(), load_opcodes.op_codes.begin(),
							   load_opcodes.op_codes.begin() + load_opcodes.size_in_bytes);
		break;
	default:
			// Unsupported size (0, 24, 40, 48, 56, etc.) - skip quietly
		FLASH_LOG_FORMAT(Codegen, Warning, "loadValueFromStack: Unsupported size {} bits, skipping", size_in_bits);
		return;
	}
	textSectionData.insert(textSectionData.end(), load_opcodes.op_codes.begin(),
						   load_opcodes.op_codes.begin() + load_opcodes.size_in_bytes);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitStoreWordToFrame(X64Register source_reg, int32_t offset) {
	textSectionData.push_back(0x66); // Operand-size override for 16-bit
	bool needs_rex = static_cast<uint8_t>(source_reg) >= static_cast<uint8_t>(X64Register::R8);
	if (needs_rex) {
		uint8_t rex = 0x40 | (1 << 2); // REX.R
		textSectionData.push_back(rex);
	}
	textSectionData.push_back(0x89);
	uint8_t reg_bits = static_cast<uint8_t>(source_reg) & 0x07;
	uint8_t mod_field = (offset >= -128 && offset <= 127) ? 0x01 : 0x02;
	if (offset == 0) {
		mod_field = 0x01;
	}
	uint8_t modrm = (mod_field << 6) | (reg_bits << 3) | 0x05;
	textSectionData.push_back(modrm);
	if (mod_field == 0x01) {
		textSectionData.push_back(static_cast<uint8_t>(offset));
	} else {
		uint32_t offset_u32 = static_cast<uint32_t>(offset);
		textSectionData.push_back(offset_u32 & 0xFF);
		textSectionData.push_back((offset_u32 >> 8) & 0xFF);
		textSectionData.push_back((offset_u32 >> 16) & 0xFF);
		textSectionData.push_back((offset_u32 >> 24) & 0xFF);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitStoreByteToFrame(X64Register source_reg, int32_t offset) {
	bool needs_rex = static_cast<uint8_t>(source_reg) >= static_cast<uint8_t>(X64Register::R8);
	if (needs_rex) {
		uint8_t rex = 0x40 | (1 << 2); // REX.R
		textSectionData.push_back(rex);
	}
	textSectionData.push_back(0x88);
	uint8_t reg_bits = static_cast<uint8_t>(source_reg) & 0x07;
	uint8_t mod_field = (offset >= -128 && offset <= 127) ? 0x01 : 0x02;
	if (offset == 0) {
		mod_field = 0x01;
	}
	uint8_t modrm = (mod_field << 6) | (reg_bits << 3) | 0x05;
	textSectionData.push_back(modrm);
	if (mod_field == 0x01) {
		textSectionData.push_back(static_cast<uint8_t>(offset));
	} else {
		uint32_t offset_u32 = static_cast<uint32_t>(offset);
		textSectionData.push_back(offset_u32 & 0xFF);
		textSectionData.push_back((offset_u32 >> 8) & 0xFF);
		textSectionData.push_back((offset_u32 >> 16) & 0xFF);
		textSectionData.push_back((offset_u32 >> 24) & 0xFF);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::storeValueToStack(int32_t offset, int size_in_bits, X64Register source_reg) {
	switch (size_in_bits) {
	case 64:
	case 32:
		emitMovToFrameSized(
			SizedRegister{source_reg, 64, false},  // source: 64-bit register
			SizedStackSlot{offset, size_in_bits, false}	// dest: sized stack slot
		);
		break;
	case 16:
		emitStoreWordToFrame(source_reg, offset);
		break;
	case 8:
		emitStoreByteToFrame(source_reg, offset);
		break;
	default:
			// Unsupported size - skip quietly
		FLASH_LOG_FORMAT(Codegen, Warning, "storeValueToStack: Unsupported size {} bits, skipping", size_in_bits);
		break;
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::loadValueFromGlobal(StringHandle global_name, int size_in_bits, X64Register target_reg) {
	uint8_t reg_bits = static_cast<uint8_t>(target_reg) & 0x07;
	bool needs_rex = static_cast<uint8_t>(target_reg) >= static_cast<uint8_t>(X64Register::R8);
	switch (size_in_bits) {
	case 64: {
		uint8_t rex = 0x48;
		if (needs_rex) {
			rex |= (1 << 2); // REX.R
		}
		textSectionData.push_back(rex);
		textSectionData.push_back(0x8B);
		uint8_t modrm = 0x05 | (reg_bits << 3);
		textSectionData.push_back(modrm);
		appendRipRelativePlaceholder(global_name);
		break;
	}
	case 32: {
		if (needs_rex) {
			uint8_t rex = 0x40 | (1 << 2); // REX.R
			textSectionData.push_back(rex);
		}
		textSectionData.push_back(0x8B);
		uint8_t modrm = 0x05 | (reg_bits << 3);
		textSectionData.push_back(modrm);
		appendRipRelativePlaceholder(global_name);
		break;
	}
	case 16:
	case 8: {
		if (needs_rex) {
			uint8_t rex = 0x40 | (1 << 2); // REX.R
			textSectionData.push_back(rex);
		}
		textSectionData.push_back(0x0F);
		textSectionData.push_back(size_in_bits == 16 ? 0xB7 : 0xB6);
		uint8_t modrm = 0x05 | (reg_bits << 3);
		textSectionData.push_back(modrm);
		appendRipRelativePlaceholder(global_name);
		break;
	}
	default:
			// Unsupported size - skip quietly
		FLASH_LOG_FORMAT(Codegen, Warning, "loadValueFromGlobal: Unsupported size {} bits, skipping", size_in_bits);
		break;
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::moveImmediateToRegister(X64Register reg, uint64_t value) {
	uint8_t rex = 0x48;
	if (static_cast<uint8_t>(reg) >= static_cast<uint8_t>(X64Register::R8)) {
		rex |= 0x01;
	}
	textSectionData.push_back(rex);
	textSectionData.push_back(0xB8 + (static_cast<uint8_t>(reg) & 0x07));
	for (int i = 0; i < 8; ++i) {
		textSectionData.push_back(static_cast<uint8_t>((value >> (i * 8)) & 0xFF));
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::loadValuePointedByRegister(X64Register reg, int value_size_bits) {
	int element_size_bytes = value_size_bits / 8;
	if (value_size_bits <= 8) {
		element_size_bytes = 1;
	}
	if (element_size_bytes != 1 && element_size_bytes != 2 && element_size_bytes != 4 && element_size_bytes != 8) {
			// Unsupported size - skip quietly
		FLASH_LOG_FORMAT(Codegen, Warning, "loadValuePointedByRegister: Unsupported size {} bytes, skipping", element_size_bytes);
		return;
	}

	bool use_temp_reg = reg != X64Register::RAX;
	if (use_temp_reg) {
		auto mov_to_rax = regAlloc.get_reg_reg_move_op_code(X64Register::RAX, reg, 8);
		textSectionData.insert(textSectionData.end(), mov_to_rax.op_codes.begin(),
							   mov_to_rax.op_codes.begin() + mov_to_rax.size_in_bytes);
	}

	emitLoadFromAddressInRAX(textSectionData, element_size_bytes);

	if (use_temp_reg) {
		auto mov_back = regAlloc.get_reg_reg_move_op_code(reg, X64Register::RAX, 8);
		textSectionData.insert(textSectionData.end(), mov_back.op_codes.begin(),
							   mov_back.op_codes.begin() + mov_back.size_in_bytes);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::loadValueFromReferenceSlot(int32_t offset, const typename IrToObjConverter<TWriterClass>::IndirectStorageInfo& ref_info, X64Register target_reg) {
	emitMovFromFrame(target_reg, offset);
	loadValuePointedByRegister(target_reg, ref_info.value_size_bits.value);
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::loadAddressForOperand(const IrInstruction& instruction, size_t operand_index, X64Register target_reg) {
	if (instruction.isOperandType<std::string_view>(operand_index)) {
		auto name = instruction.getOperandAs<std::string_view>(operand_index);
		auto it = variable_scopes.back().variables.find(StringTable::getOrInternStringHandle(name));
		if (it == variable_scopes.back().variables.end()) {
			return false;
		}
		emitLeaFromFrame(target_reg, it->second.offset);
		return true;
	}
	if (instruction.isOperandType<std::string>(operand_index)) {
		auto name = instruction.getOperandAs<std::string>(operand_index);
		auto it = variable_scopes.back().variables.find(StringTable::getOrInternStringHandle(name));
		if (it == variable_scopes.back().variables.end()) {
			return false;
		}
		emitLeaFromFrame(target_reg, it->second.offset);
		return true;
	}
	if (instruction.isOperandType<TempVar>(operand_index)) {
		auto temp = instruction.getOperandAs<TempVar>(operand_index);
		int32_t src_offset = getStackOffsetFromTempVar(temp);
		if (hasIndirectStackStorage(src_offset)) {
			emitMovFromFrame(target_reg, src_offset);
			return true;
		}
		emitLeaFromFrame(target_reg, src_offset);
		return true;
	}
	if (instruction.isOperandType<StringHandle>(operand_index) || instruction.isOperandType<LocalVarId>(operand_index)) {
		const VariableKey key = variableKeyOf(instruction.getOperand(operand_index)).value();
		const VariableInfo* info = findVariableInfo(key);
		if (info == nullptr) {
			return false;
		}
		emitLeaFromFrame(target_reg, info->offset);
		return true;
	}
	return false;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::storeValueToGlobal(StringHandle global_name, int size_in_bits, X64Register source_reg) {
	uint8_t reg_bits = static_cast<uint8_t>(source_reg) & 0x07;
	bool needs_rex = static_cast<uint8_t>(source_reg) >= static_cast<uint8_t>(X64Register::R8);
	switch (size_in_bits) {
	case 64: {
		uint8_t rex = 0x48;
		if (needs_rex) {
			rex |= (1 << 2);
		}
		textSectionData.push_back(rex);
		textSectionData.push_back(0x89);
		uint8_t modrm = 0x05 | (reg_bits << 3);
		textSectionData.push_back(modrm);
		appendRipRelativePlaceholder(global_name);
		break;
	}
	case 32: {
		if (needs_rex) {
			uint8_t rex = 0x40 | (1 << 2);
			textSectionData.push_back(rex);
		}
		textSectionData.push_back(0x89);
		uint8_t modrm = 0x05 | (reg_bits << 3);
		textSectionData.push_back(modrm);
		appendRipRelativePlaceholder(global_name);
		break;
	}
	case 16: {
		textSectionData.push_back(0x66);
		if (needs_rex) {
			uint8_t rex = 0x40 | (1 << 2);
			textSectionData.push_back(rex);
		}
		textSectionData.push_back(0x89);
		uint8_t modrm = 0x05 | (reg_bits << 3);
		textSectionData.push_back(modrm);
		appendRipRelativePlaceholder(global_name);
		break;
	}
	case 8: {
		if (needs_rex) {
			uint8_t rex = 0x40 | (1 << 2);
			textSectionData.push_back(rex);
		}
		textSectionData.push_back(0x88);
		uint8_t modrm = 0x05 | (reg_bits << 3);
		textSectionData.push_back(modrm);
		appendRipRelativePlaceholder(global_name);
		break;
	}
	default:
			// Unsupported size - skip quietly
		FLASH_LOG_FORMAT(Codegen, Warning, "storeValueToGlobal: Unsupported size {} bits, skipping", size_in_bits);
		break;
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::loadUnaryOperandValue(const typename IrToObjConverter<TWriterClass>::UnaryOperandLocation& location, int size_in_bits, X64Register target_reg) {
	switch (location.kind) {
	case UnaryOperandLocation::Kind::Stack:
		loadValueFromStack(location.stack_offset, size_in_bits, target_reg);
		break;
	case UnaryOperandLocation::Kind::Global:
		loadValueFromGlobal(location.global_name, size_in_bits, target_reg);
		break;
	default:
		throw InternalError("Unhandled UnaryOperandLocation kind in loadUnaryOperandValue");
		break;
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::storeUnaryOperandValue(const typename IrToObjConverter<TWriterClass>::UnaryOperandLocation& location, int size_in_bits, X64Register source_reg) {
	switch (location.kind) {
	case UnaryOperandLocation::Kind::Stack:
		storeValueToStack(location.stack_offset, size_in_bits, source_reg);
		break;
	case UnaryOperandLocation::Kind::Global:
		storeValueToGlobal(location.global_name, size_in_bits, source_reg);
		break;
	default:
		throw InternalError("Unhandled UnaryOperandLocation kind in storeUnaryOperandValue");
		break;
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::storeIncDecResultValue(TempVar result_var, X64Register source_reg, int size_in_bits) {
		// getStackOffsetFromTempVar automatically allocates stack space if needed
	int32_t offset = getStackOffsetFromTempVar(result_var);
	storeValueToStack(offset, size_in_bits, source_reg);
}

template <class TWriterClass>
typename IrToObjConverter<TWriterClass>::UnaryOperandLocation IrToObjConverter<TWriterClass>::resolveTypedValueLocation(const TypedValue& typed_value) {
	if (const auto* temp_var = std::get_if<TempVar>(&typed_value.value)) {
		auto temp = *temp_var;
		return UnaryOperandLocation::stack(getStackOffsetFromTempVar(temp));
	}

	if (const auto* local_id = std::get_if<LocalVarId>(&typed_value.value)) {
		return UnaryOperandLocation::stack(getVariableOffsetOrThrow(*local_id, "resolveTypedValueLocation"));
	}

	if (const auto* string = std::get_if<StringHandle>(&typed_value.value)) {
		StringHandle name = *string;
		if (auto offset = findIdentifierStackOffset(name); offset.has_value()) {
			return UnaryOperandLocation::stack(offset.value());
		}
		return UnaryOperandLocation::global(name);
	}

		// IrValue can also contain immediate values (unsigned long long, double)
		// For inc/dec operations, these should not occur
	throw InternalError("Unsupported typed value for unary operand location (immediate values not allowed)");
	return UnaryOperandLocation::stack(0);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitIncDecInstruction(X64Register target_reg, bool is_increment) {
	uint8_t rex = 0x48;
	if (static_cast<uint8_t>(target_reg) >= static_cast<uint8_t>(X64Register::R8)) {
		rex |= 0x01; // Extend r/m field for high registers
	}
	textSectionData.push_back(rex);
	textSectionData.push_back(0x83);
	uint8_t opcode_base = is_increment ? 0xC0 : 0xE8;
	textSectionData.push_back(opcode_base + (static_cast<uint8_t>(target_reg) & 0x07));
	textSectionData.push_back(0x01);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleIncDecCommon(const IrInstruction& instruction, typename IrToObjConverter<TWriterClass>::IncDecKind kind) {
		// Extract UnaryOp from typed payload
	const UnaryOp& unary_op = instruction.getTypedPayload<UnaryOp>();

	int size_in_bits = unary_op.value.size_in_bits.value;
	UnaryOperandLocation operand_location = resolveTypedValueLocation(unary_op.value);
	X64Register target_reg = X64Register::RAX;
	loadUnaryOperandValue(operand_location, size_in_bits, target_reg);

	bool is_post = (kind == IncDecKind::PostIncrement || kind == IncDecKind::PostDecrement);
	bool is_increment = (kind == IncDecKind::PreIncrement || kind == IncDecKind::PostIncrement);

	if (is_post) {
		storeIncDecResultValue(unary_op.result, target_reg, size_in_bits);
	}

	emitIncDecInstruction(target_reg, is_increment);
	storeUnaryOperandValue(operand_location, size_in_bits, target_reg);

	if (!is_post) {
		storeIncDecResultValue(unary_op.result, target_reg, size_in_bits);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::storeConversionResult(const IrInstruction& instruction, X64Register result_reg, int size_in_bits) {
	TempVar result_var;
		// Try to get result from typed payload first
	if (instruction.hasTypedPayload()) {
		const auto& op = instruction.getTypedPayload<TypeConversionOp>();
		result_var = op.result;
	} else {
		result_var = instruction.getOperandAs<TempVar>(0);
	}
	int32_t result_offset = getStackOffsetFromTempVar(result_var);
	regAlloc.set_stack_variable_offset(result_reg, result_offset, size_in_bits);
		// Don't store to memory yet - keep the value in the register for efficiency
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handlePreIncrement(const IrInstruction& instruction) {
	handleIncDecCommon(instruction, IncDecKind::PreIncrement);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handlePostIncrement(const IrInstruction& instruction) {
	handleIncDecCommon(instruction, IncDecKind::PostIncrement);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handlePreDecrement(const IrInstruction& instruction) {
	handleIncDecCommon(instruction, IncDecKind::PreDecrement);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handlePostDecrement(const IrInstruction& instruction) {
	handleIncDecCommon(instruction, IncDecKind::PostDecrement);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleUnaryOperation(const IrInstruction& instruction, typename IrToObjConverter<TWriterClass>::UnaryOperation op) {
		// Extract UnaryOp from typed payload
	const UnaryOp& unary_op = instruction.getTypedPayload<UnaryOp>();

	int size_in_bits = unary_op.value.size_in_bits.value;

		// Load the operand into a register
	X64Register result_physical_reg;
	if (std::holds_alternative<TempVar>(unary_op.value.value)) {
		auto temp_var = std::get<TempVar>(unary_op.value.value);
		auto stack_offset = getStackOffsetFromTempVar(temp_var);
		if (auto reg_opt = regAlloc.tryGetStackVariableRegister(stack_offset); reg_opt.has_value()) {
			result_physical_reg = reg_opt.value();
		} else {
			result_physical_reg = allocateRegisterWithSpilling();
			emitMovFromFrameBySize(result_physical_reg, stack_offset, size_in_bits);
			regAlloc.flushSingleDirtyRegister(result_physical_reg);
		}
	} else if (std::holds_alternative<unsigned long long>(unary_op.value.value)) {
			// Load immediate value
		result_physical_reg = allocateRegisterWithSpilling();
		auto imm_value = std::get<unsigned long long>(unary_op.value.value);
		uint8_t rex_prefix = 0x48;
		uint8_t reg_num = static_cast<uint8_t>(result_physical_reg);
		if (reg_num >= 8) {
			rex_prefix |= 0x01;
			reg_num &= 0x07;
		}
		std::array<uint8_t, 10> movInst = {rex_prefix, static_cast<uint8_t>(0xB8 + reg_num), 0, 0, 0, 0, 0, 0, 0, 0};
		std::memcpy(&movInst[2], &imm_value, sizeof(imm_value));
		textSectionData.insert(textSectionData.end(), movInst.begin(), movInst.end());
	} else if (std::holds_alternative<StringHandle>(unary_op.value.value) || std::holds_alternative<LocalVarId>(unary_op.value.value)) {
			// Load from variable (could be local or global)
		result_physical_reg = allocateRegisterWithSpilling();
		const VariableInfo* var_info = findVariableInfo(variableKeyOf(unary_op.value.value).value());
		if (var_info != nullptr) {
				// It's a local variable on the stack - use the correct size
			auto stack_offset = var_info->offset;
			emitMovFromFrameBySize(result_physical_reg, stack_offset, size_in_bits);
		} else {
				// It's a global variable - this shouldn't happen for unary ops on locals
				// but we need to handle it for completeness
			throw InternalError("Global variables not yet supported in unary operations");
		}
		regAlloc.flushSingleDirtyRegister(result_physical_reg);
	} else {
		throw InternalError("Unsupported operand type for unary operation");
		result_physical_reg = X64Register::RAX;
	}

		// Perform the specific unary operation
	switch (op) {
	case UnaryOperation::LogicalNot: {
				// Compare with 0: cmp reg, 0 (using full instruction encoding with REX support)
		uint8_t reg_num = static_cast<uint8_t>(result_physical_reg);
		uint8_t rex_prefix = 0x48; // REX.W for 64-bit operation
		if (reg_num >= 8) {
			rex_prefix |= 0x01; // Set REX.B for R8-R15
			reg_num &= 0x07;
		}
		uint8_t modrm = 0xF8 | reg_num; // mod=11, opcode_ext=111 (CMP), r/m=reg
		std::array<uint8_t, 4> cmpInst = {rex_prefix, 0x83, modrm, 0x00};
		textSectionData.insert(textSectionData.end(), cmpInst.begin(), cmpInst.end());

				// Set result to 1 if zero (sete), 0 otherwise
		uint8_t sete_rex = 0x00;
		uint8_t sete_reg = static_cast<uint8_t>(result_physical_reg);
		if (sete_reg >= 8) {
			sete_rex = 0x41; // REX with B bit for R8-R15
			sete_reg &= 0x07;
		} else if (sete_reg >= 4) {
					// RSP, RBP, RSI, RDI need REX to access low byte
			sete_rex = 0x40;
		}
		if (sete_rex != 0) {
			textSectionData.push_back(sete_rex);
		}
		std::array<uint8_t, 3> seteInst = {0x0F, 0x94, static_cast<uint8_t>(0xC0 | sete_reg)};
		textSectionData.insert(textSectionData.end(), seteInst.begin(), seteInst.end());

		// Zero-extend the low byte to full register: movzx r32, r8
		// This is essential because sete only sets the low byte, leaving high bytes unchanged.
		// include_rex_w=true ensures a REX prefix is always emitted, which is required
		// because the 4-byte emit pattern below unconditionally includes rex_prefix.
		auto movzx_encoding = encodeRegToRegInstruction(result_physical_reg, result_physical_reg, /* include_rex_w = */ true);
		std::array<uint8_t, 4> movzxInst = {movzx_encoding.rex_prefix, 0x0F, 0xB6, movzx_encoding.modrm_byte};
		textSectionData.insert(textSectionData.end(), movzxInst.begin(), movzxInst.end());
		break;
	}
	case UnaryOperation::BitwiseNot:
	case UnaryOperation::Negate: {
				// Unified NOT/NEG instruction: REX.W F7 /opcode_ext r64
		uint8_t opcode_ext = static_cast<uint8_t>(op);
		std::array<uint8_t, 3> unaryInst = {0x48, 0xF7, 0xC0};
		unaryInst[2] = 0xC0 + (opcode_ext << 3) + static_cast<uint8_t>(result_physical_reg);
		textSectionData.insert(textSectionData.end(), unaryInst.begin(), unaryInst.end());
		break;
	}
	}

		// Store the result - associate register with result temp variable's stack offset
	int32_t result_offset = getStackOffsetFromTempVar(unary_op.result);
	regAlloc.set_stack_variable_offset(result_physical_reg, result_offset, size_in_bits);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleSignExtend(const IrInstruction& instruction) {
		// Sign extension: movsx dest, src
	const ConversionOp& conv_op = instruction.getTypedPayload<ConversionOp>();
	int fromSize = conv_op.from.size_in_bits.value;
	int toSize = conv_op.to_size;

		// Get source value into a register
	X64Register source_reg = loadTypedValueIntoRegister(conv_op.from);

		// Allocate result register
	X64Register result_reg = allocateRegisterWithSpilling();

	// Generate movsx instruction based on size combination
	if (fromSize == 8 && (toSize == 16 || toSize == 32 || toSize == 64)) {
		// movsx r32/r64, r8: REX 0F BE /r (sign-extend byte to dword/qword)
		// A 16-bit result uses the low word of the sign-extended dword.
		uint8_t rex = (toSize == 64) ? 0x48 : 0x40;
		if (static_cast<uint8_t>(result_reg) >= 8)
			rex |= 0x04; // REX.R
		if (static_cast<uint8_t>(source_reg) >= 8)
			rex |= 0x01; // REX.B

		uint8_t modrm = 0xC0 | ((static_cast<uint8_t>(result_reg) & 0x07) << 3) | (static_cast<uint8_t>(source_reg) & 0x07);
		std::array<uint8_t, 4> movsx = {rex, 0x0F, 0xBE, modrm};
		textSectionData.insert(textSectionData.end(), movsx.begin(), movsx.end());
	} else if (fromSize == 16 && (toSize == 32 || toSize == 64)) {
			// movsx r32/r64, r16: REX 0F BF /r (sign-extend word to dword/qword)
		uint8_t rex = (toSize == 64) ? 0x48 : 0x40;
		if (static_cast<uint8_t>(result_reg) >= 8)
			rex |= 0x04; // REX.R
		if (static_cast<uint8_t>(source_reg) >= 8)
			rex |= 0x01; // REX.B

		uint8_t modrm = 0xC0 | ((static_cast<uint8_t>(result_reg) & 0x07) << 3) | (static_cast<uint8_t>(source_reg) & 0x07);
		std::array<uint8_t, 4> movsx = {rex, 0x0F, 0xBF, modrm};
		textSectionData.insert(textSectionData.end(), movsx.begin(), movsx.end());
	} else if (fromSize == 32 && toSize == 64) {
			// movsxd r64, r32: REX.W 63 /r (sign-extend dword to qword)
		uint8_t rex = 0x48; // REX.W
		if (static_cast<uint8_t>(result_reg) >= 8)
			rex |= 0x04; // REX.R
		if (static_cast<uint8_t>(source_reg) >= 8)
			rex |= 0x01; // REX.B

		uint8_t modrm = 0xC0 | ((static_cast<uint8_t>(result_reg) & 0x07) << 3) | (static_cast<uint8_t>(source_reg) & 0x07);
		std::array<uint8_t, 3> movsx = {rex, 0x63, modrm};
		textSectionData.insert(textSectionData.end(), movsx.begin(), movsx.end());
	} else {
			// Fallback or no extension needed: just copy
		auto encoding = encodeRegToRegInstruction(result_reg, source_reg);
		std::array<uint8_t, 3> mov = {encoding.rex_prefix, 0x89, encoding.modrm_byte};
		textSectionData.insert(textSectionData.end(), mov.begin(), mov.end());
	}

		// Store result - associate register with result temp variable's stack offset
	int32_t result_offset = getStackOffsetFromTempVar(conv_op.result);
	regAlloc.set_stack_variable_offset(result_reg, result_offset, toSize);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleZeroExtend(const IrInstruction& instruction) {
		// Zero extension: movzx dest, src
	const ConversionOp& conv_op = instruction.getTypedPayload<ConversionOp>();
	int fromSize = conv_op.from.size_in_bits.value;
	int toSize = conv_op.to_size;

		// If source size is 0 (unknown/auto type) or equal to target size, this is a no-op.
		// The value is already in the correct format, just ensure register tracking.
	if (fromSize == 0 || fromSize == toSize) {
			// Get source value's register (or load it if needed)
		X64Register source_reg = loadTypedValueIntoRegister(conv_op.from);
			// Associate it with the result TempVar - no code generation needed
		int32_t result_offset = getStackOffsetFromTempVar(conv_op.result);
		regAlloc.set_stack_variable_offset(source_reg, result_offset, toSize);
		return;
	}

		// Get source value into a register
	X64Register source_reg = loadTypedValueIntoRegister(conv_op.from);

		// Allocate result register
	X64Register result_reg = allocateRegisterWithSpilling();

// Generate movzx instruction.  The opcode follows the source width: B6
		// zero-extends a byte, B7 a word.  Both widths are widened all the way to
		// a qword destination, because encodeRegToRegInstruction's default
		// include_rex_w supplies the REX.W that makes the result 64-bit clean.
		// Only widening to 32 was listed here before, so an 8- or 16-bit source
		// going to a 64-bit integer fell into the plain-mov fallback below, which
		// copies just the low bits and leaves the upper half of the result holding
		// whatever the register already contained. That is why a cast such as
		// (unsigned long)some_unsigned_char read uninitialized register bits.
	if (fromSize == 8 || fromSize == 16) {
		auto encoding = encodeRegToRegInstruction(result_reg, source_reg);
		const uint8_t movzx_opcode = (fromSize == 8) ? 0xB6 : 0xB7;
		std::array<uint8_t, 4> movzx = {encoding.rex_prefix, 0x0F, movzx_opcode, encoding.modrm_byte};
		textSectionData.insert(textSectionData.end(), movzx.begin(), movzx.end());
	} else if (fromSize == 32 && toSize == 64) {
		// mov r32, r/m32 (implicitly zero-extends to 64 bits on x86-64)
		auto encoding = encodeRegToRegInstruction(source_reg, result_reg, false);
		if (encoding.rex_prefix != 0)
			textSectionData.push_back(encoding.rex_prefix);
		textSectionData.push_back(0x89);
		textSectionData.push_back(encoding.modrm_byte);
	} else {
			// Fallback: just copy
		auto encoding = encodeRegToRegInstruction(result_reg, source_reg);
		std::array<uint8_t, 3> mov = {encoding.rex_prefix, 0x89, encoding.modrm_byte};
		textSectionData.insert(textSectionData.end(), mov.begin(), mov.end());
	}

		// Store result - associate register with result temp variable's stack offset
	int32_t result_offset = getStackOffsetFromTempVar(conv_op.result);
	regAlloc.set_stack_variable_offset(result_reg, result_offset, toSize);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleTruncate(const IrInstruction& instruction) {
		// Truncation: just use the lower bits by moving to a smaller register
	const ConversionOp& conv_op = instruction.getTypedPayload<ConversionOp>();
	int toSize = conv_op.to_size;

		// Get source value into a register
	X64Register source_reg = loadTypedValueIntoRegister(conv_op.from);

		// Allocate result register
	X64Register result_reg = allocateRegisterWithSpilling();

		// Generate appropriate MOV instruction based on target size
		// On x86-64, moving to a smaller register automatically truncates
	if (toSize == 8) {
			// mov r8, r8 (byte to byte) - just copy the low byte
			// Use movzx to ensure we only get the low byte
		uint8_t rex = 0x40;
		if (static_cast<uint8_t>(result_reg) >= 8)
			rex |= 0x04; // REX.R
		if (static_cast<uint8_t>(source_reg) >= 8)
			rex |= 0x01; // REX.B

		uint8_t modrm = 0xC0 | ((static_cast<uint8_t>(result_reg) & 0x07) << 3) | (static_cast<uint8_t>(source_reg) & 0x07);
		std::array<uint8_t, 4> movzx = {rex, 0x0F, 0xB6, modrm};
		logAsmEmit("handleTruncate 8-bit MOVZX", movzx.data(), movzx.size());
		textSectionData.insert(textSectionData.end(), movzx.begin(), movzx.end());
	} else if (toSize == 16) {
			// mov r16, r16 (word to word)
			// Use movzx to ensure we only get the low word
		uint8_t rex = 0x40;
		if (static_cast<uint8_t>(result_reg) >= 8)
			rex |= 0x04; // REX.R
		if (static_cast<uint8_t>(source_reg) >= 8)
			rex |= 0x01; // REX.B

		uint8_t modrm = 0xC0 | ((static_cast<uint8_t>(result_reg) & 0x07) << 3) | (static_cast<uint8_t>(source_reg) & 0x07);
		std::array<uint8_t, 4> movzx = {rex, 0x0F, 0xB7, modrm};
		textSectionData.insert(textSectionData.end(), movzx.begin(), movzx.end());
	} else if (toSize == 32) {
			// mov r32, r32 (dword to dword) - implicitly zero-extends on x86-64
			// For MOV r/m32, r32 (opcode 89): reg field is SOURCE, r/m field is DEST
			// So we put source_reg in reg field and result_reg in r/m field
		uint8_t modrm = 0xC0 | ((static_cast<uint8_t>(source_reg) & 0x07) << 3) | (static_cast<uint8_t>(result_reg) & 0x07);

			// Check if we need REX prefix
		if (static_cast<uint8_t>(result_reg) >= 8 || static_cast<uint8_t>(source_reg) >= 8) {
			uint8_t rex = 0x40;
			if (static_cast<uint8_t>(source_reg) >= 8)
				rex |= 0x04; // REX.R for source in reg field
			if (static_cast<uint8_t>(result_reg) >= 8)
				rex |= 0x01; // REX.B for dest in r/m field
			std::array<uint8_t, 3> mov = {rex, 0x89, modrm};
			textSectionData.insert(textSectionData.end(), mov.begin(), mov.end());
		} else {
			std::array<uint8_t, 2> mov = {0x89, modrm};
			textSectionData.insert(textSectionData.end(), mov.begin(), mov.end());
		}
	} else {
			// 64-bit or fallback: just copy the whole register
			// For MOV r/m64, r64 (opcode 89): reg field is SOURCE, r/m field is DEST
		auto encoding = encodeRegToRegInstruction(source_reg, result_reg);
		std::array<uint8_t, 3> mov = {encoding.rex_prefix, 0x89, encoding.modrm_byte};
		textSectionData.insert(textSectionData.end(), mov.begin(), mov.end());
	}

		// Store result - associate register with result temp variable's stack offset
	int32_t result_offset = getStackOffsetFromTempVar(conv_op.result);
	regAlloc.set_stack_variable_offset(result_reg, result_offset, toSize);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleFloatToInt(const IrInstruction& instruction) {
		// FloatToInt: convert float/double to integer
	auto& op = instruction.getTypedPayload<TypeConversionOp>();

		// Load source value into XMM register
	X64Register source_xmm = X64Register::Count;
	if (std::holds_alternative<TempVar>(op.from.value)) {
		auto temp_var = std::get<TempVar>(op.from.value);
		auto stack_offset = getStackOffsetFromTempVar(temp_var);
			// Check if the value is already in an XMM register
		if (auto existing_reg = regAlloc.tryGetStackVariableRegister(stack_offset); existing_reg.has_value()) {
			source_xmm = existing_reg.value();
		} else {
			source_xmm = allocateXMMRegisterWithSpilling();
			bool is_float = (op.from.effectiveIrType() == IrType::Float);
			emitFloatMovFromFrame(source_xmm, stack_offset, is_float);
		}
	} else {
		if (!std::holds_alternative<StringHandle>(op.from.value) && !std::holds_alternative<LocalVarId>(op.from.value))
			throw InternalError("handleFloatToInt: Expected StringHandle, LocalVarId, or TempVar type");
		const VariableInfo* var_it = findVariableInfo(variableKeyOf(op.from.value).value());
		if (var_it == nullptr)
			throw InternalError("handleFloatToInt: Variable not found in variables");
			// Check if the value is already in an XMM register
		if (auto existing_reg = regAlloc.tryGetStackVariableRegister(var_it->offset); existing_reg.has_value()) {
			source_xmm = existing_reg.value();
		} else {
			source_xmm = allocateXMMRegisterWithSpilling();
			bool is_float = (op.from.effectiveIrType() == IrType::Float);
			emitFloatMovFromFrame(source_xmm, var_it->offset, is_float);
		}
	}

		// Allocate result GPR
	X64Register result_reg = allocateRegisterWithSpilling();

		// cvttss2si (float to int) or cvttsd2si (double to int)
		// For 32-bit: F3 0F 2C /r (cvttss2si r32, xmm) or F2 0F 2C /r (cvttsd2si r32, xmm)
		// For 64-bit: F3 REX.W 0F 2C /r (cvttss2si r64, xmm) or F2 REX.W 0F 2C /r (cvttsd2si r64, xmm)
	bool is_float = (op.from.effectiveIrType() == IrType::Float);
	uint8_t prefix = is_float ? 0xF3 : 0xF2;

		// Only use REX.W for 64-bit result
	bool need_rex_w = (op.to_size_in_bits == SizeInBits{64});
	uint8_t rex = need_rex_w ? 0x48 : 0x40;

		// Add REX.R if result register >= 8
	if (static_cast<uint8_t>(result_reg) >= 8)
		rex |= 0x04;

		// Add REX.B if XMM register >= 8
	uint8_t xmm_bits = static_cast<uint8_t>(source_xmm) - static_cast<uint8_t>(X64Register::XMM0);
	if (xmm_bits >= 8)
		rex |= 0x01;

	uint8_t modrm = 0xC0 | ((static_cast<uint8_t>(result_reg) & 0x07) << 3) | (xmm_bits & 0x07);

		// Only emit REX prefix if needed (64-bit or extended registers)
	if (rex != 0x40) {
		std::array<uint8_t, 5> cvtt = {prefix, rex, 0x0F, 0x2C, modrm};
		textSectionData.insert(textSectionData.end(), cvtt.begin(), cvtt.end());
	} else {
		std::array<uint8_t, 4> cvtt = {prefix, 0x0F, 0x2C, modrm};
		textSectionData.insert(textSectionData.end(), cvtt.begin(), cvtt.end());
	}

		// Release XMM register
	regAlloc.release(source_xmm);

		// Store result
	storeConversionResult(instruction, result_reg, op.to_size_in_bits.value);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleIntToFloat(const IrInstruction& instruction) {
		// IntToFloat: convert integer to float/double
	auto& op = instruction.getTypedPayload<TypeConversionOp>();

		// Load source value into GPR
	X64Register source_reg = loadTypedValueIntoRegister(op.from);

		// Allocate result XMM register
	X64Register result_xmm = allocateXMMRegisterWithSpilling();

		// cvtsi2ss (int to float) or cvtsi2sd (int to double)
		// Opcode: F3 REX.W 0F 2A /r (cvtsi2ss xmm, r64) for float
		// Opcode: F2 REX.W 0F 2A /r (cvtsi2sd xmm, r64) for double
	bool is_float = (op.to_type_index.category() == TypeCategory::Float);
	uint8_t prefix = is_float ? 0xF3 : 0xF2;

	uint8_t rex = 0x48;	// REX.W for 64-bit source
	uint8_t xmm_bits = static_cast<uint8_t>(result_xmm) - static_cast<uint8_t>(X64Register::XMM0);
	if (xmm_bits >= 8)
		rex |= 0x04;	 // REX.R
	if (static_cast<uint8_t>(source_reg) >= 8)
		rex |= 0x01;	 // REX.B

	uint8_t modrm = 0xC0 | ((xmm_bits & 0x07) << 3) | (static_cast<uint8_t>(source_reg) & 0x07);
	std::array<uint8_t, 5> cvt = {prefix, rex, 0x0F, 0x2A, modrm};
	textSectionData.insert(textSectionData.end(), cvt.begin(), cvt.end());

		// Release source GPR
	regAlloc.release(source_reg);

		// Store result XMM to stack
	auto result_offset = getStackOffsetFromTempVar(op.result);
	emitFloatStoreToAddressWithOffset(textSectionData, result_xmm, X64Register::RBP, result_offset, is_float);
	regAlloc.set_stack_variable_offset(result_xmm, result_offset, op.to_size_in_bits.value);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleFloatToFloat(const IrInstruction& instruction) {
		// FloatToFloat: convert float <-> double
	auto& op = instruction.getTypedPayload<TypeConversionOp>();

		// Load source value into XMM register
	X64Register source_xmm = X64Register::Count;
	if (const auto* temp_var_ptr = std::get_if<TempVar>(&op.from.value)) {
		auto temp_var = *temp_var_ptr;
		auto stack_offset = getStackOffsetFromTempVar(temp_var);
		source_xmm = allocateXMMRegisterWithSpilling();
		bool is_float = (op.from.effectiveIrType() == IrType::Float);
		emitFloatMovFromFrame(source_xmm, stack_offset, is_float);
	} else if (std::holds_alternative<StringHandle>(op.from.value) || std::holds_alternative<LocalVarId>(op.from.value)) {
		const VariableInfo* var_it = findVariableInfo(variableKeyOf(op.from.value).value());
		assert(var_it != nullptr);
		source_xmm = allocateXMMRegisterWithSpilling();
		bool is_float = (op.from.effectiveIrType() == IrType::Float);
		emitFloatMovFromFrame(source_xmm, var_it->offset, is_float);
	}

		// Allocate result XMM register
	X64Register result_xmm = allocateXMMRegisterWithSpilling();

		// cvtss2sd (float to double) or cvtsd2ss (double to float)
		// Now properly handles XMM8-XMM15 registers with REX prefix
	if (op.from.effectiveIrType() == IrType::Float && op.to_type_index.category() == TypeCategory::Double) {
			// cvtss2sd xmm, xmm (F3 [REX] 0F 5A /r)
		auto inst = generateSSEInstruction(0xF3, 0x0F, 0x5A, result_xmm, source_xmm);
		textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
	} else {
			// cvtsd2ss xmm, xmm (F2 [REX] 0F 5A /r)
		auto inst = generateSSEInstruction(0xF2, 0x0F, 0x5A, result_xmm, source_xmm);
		textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
	}

		// Release source XMM (guard against source == result under register pressure)
	if (source_xmm != result_xmm) {
		regAlloc.release(source_xmm);
	}

		// Store result XMM to stack
	auto result_offset = getStackOffsetFromTempVar(op.result);
	bool is_float_result = (op.to_type_index.category() == TypeCategory::Float);
	emitFloatStoreToAddressWithOffset(textSectionData, result_xmm, X64Register::RBP, result_offset, is_float_result);
	regAlloc.set_stack_variable_offset(result_xmm, result_offset, op.to_size_in_bits.value);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleAddAssign(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "add assignment");

		// Check if this is floating-point addition
	if (isIrFloatingPointType(ctx.result_value.effectiveIrType())) {
			// Use SSE addss (scalar single-precision) or addsd (scalar double-precision)
		if (ctx.result_value.effectiveIrType() == IrType::Float) {
				// addss xmm_dst, xmm_src (F3 [REX] 0F 58 /r)
			auto inst = generateSSEInstruction(0xF3, 0x0F, 0x58, ctx.result_physical_reg, ctx.rhs_physical_reg);
			textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
		} else {
				// addsd xmm_dst, xmm_src (F2 [REX] 0F 58 /r)
			auto inst = generateSSEInstruction(0xF2, 0x0F, 0x58, ctx.result_physical_reg, ctx.rhs_physical_reg);
			textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
		}
	} else {
			// Integer addition: Use correct register size based on operand size
			// Pass include_rex_w=false for 32-bit operations
		bool include_rex_w = (ctx.operand_size_in_bits == 64);
		auto encoding = encodeRegToRegInstruction(ctx.rhs_physical_reg, ctx.result_physical_reg, include_rex_w);

			// Only emit REX prefix if needed (will be 0 for 32-bit with regs < 8)
		if (encoding.rex_prefix != 0) {
			textSectionData.push_back(encoding.rex_prefix);
		}
		textSectionData.push_back(0x01); // ADD opcode
		textSectionData.push_back(encoding.modrm_byte);
	}
	storeArithmeticResult(ctx);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleSubAssign(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "subtract assignment");

		// Check if this is floating-point subtraction
	if (isIrFloatingPointType(ctx.result_value.effectiveIrType())) {
			// Use SSE subss (scalar single-precision) or subsd (scalar double-precision)
		if (ctx.result_value.effectiveIrType() == IrType::Float) {
				// subss xmm_dst, xmm_src (F3 [REX] 0F 5C /r)
			auto inst = generateSSEInstruction(0xF3, 0x0F, 0x5C, ctx.result_physical_reg, ctx.rhs_physical_reg);
			textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
		} else {
				// subsd xmm_dst, xmm_src (F2 [REX] 0F 5C /r)
			auto inst = generateSSEInstruction(0xF2, 0x0F, 0x5C, ctx.result_physical_reg, ctx.rhs_physical_reg);
			textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
		}
	} else {
			// Integer subtraction: Use correct register size based on operand size
			// Pass include_rex_w=false for 32-bit operations
		bool include_rex_w = (ctx.operand_size_in_bits == 64);
		auto encoding = encodeRegToRegInstruction(ctx.rhs_physical_reg, ctx.result_physical_reg, include_rex_w);

			// Only emit REX prefix if needed (will be 0 for 32-bit with regs < 8)
		if (encoding.rex_prefix != 0) {
			textSectionData.push_back(encoding.rex_prefix);
		}
		textSectionData.push_back(0x29); // SUB opcode
		textSectionData.push_back(encoding.modrm_byte);
	}
	storeArithmeticResult(ctx);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleMulAssign(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "multiply assignment");

		// Check if this is floating-point multiplication
	if (isIrFloatingPointType(ctx.result_value.effectiveIrType())) {
			// Use SSE mulss (scalar single-precision) or mulsd (scalar double-precision)
		if (ctx.result_value.effectiveIrType() == IrType::Float) {
				// mulss xmm_dst, xmm_src (F3 [REX] 0F 59 /r)
			auto inst = generateSSEInstruction(0xF3, 0x0F, 0x59, ctx.result_physical_reg, ctx.rhs_physical_reg);
			textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
		} else {
				// mulsd xmm_dst, xmm_src (F2 [REX] 0F 59 /r)
			auto inst = generateSSEInstruction(0xF2, 0x0F, 0x59, ctx.result_physical_reg, ctx.rhs_physical_reg);
			textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
		}
	} else {
			// Integer multiplication: IMUL r64, r/m64
			// Use correct register size based on operand size
			// Note: For IMUL, the reg field is the destination (result) and rm is the source (rhs)
		bool include_rex_w = (ctx.operand_size_in_bits == 64);
		auto encoding = encodeRegToRegInstruction(ctx.result_physical_reg, ctx.rhs_physical_reg, include_rex_w);

			// Only emit REX prefix if needed
		if (encoding.rex_prefix != 0) {
			textSectionData.push_back(encoding.rex_prefix);
		}
		textSectionData.push_back(0x0F);
		textSectionData.push_back(0xAF);
		textSectionData.push_back(encoding.modrm_byte);
	}
	storeArithmeticResult(ctx);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleDivAssign(const IrInstruction& instruction) {
	const BinaryOp& bin_op = instruction.getTypedPayload<BinaryOp>();

		// Check if this is floating-point division
	if (isIrFloatingPointType(bin_op.lhs.effectiveIrType())) {
		auto ctx = setupAndLoadArithmeticOperation(instruction, "divide assignment");
		if (ctx.result_value.effectiveIrType() == IrType::Float) {
				// divss xmm_dst, xmm_src (F3 [REX] 0F 5E /r)
			auto inst = generateSSEInstruction(0xF3, 0x0F, 0x5E, ctx.result_physical_reg, ctx.rhs_physical_reg);
			textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
		} else {
				// divsd xmm_dst, xmm_src (F2 [REX] 0F 5E /r)
			auto inst = generateSSEInstruction(0xF2, 0x0F, 0x5E, ctx.result_physical_reg, ctx.rhs_physical_reg);
			textSectionData.insert(textSectionData.end(), inst.op_codes.begin(), inst.op_codes.begin() + inst.size_in_bytes);
		}
		storeArithmeticResult(ctx);
		if (ctx.rhs_physical_reg != ctx.result_physical_reg) {
			regAlloc.release(ctx.rhs_physical_reg);
		}
		return;
	}

		// Integer division
	reserveDivisionFixedRegisters();
	auto ctx = setupAndLoadArithmeticOperation(instruction, "divide assignment");
	X64Register divisor_reg = preserveDivisorAcrossRaxMove(ctx.rhs_physical_reg, ctx.result_physical_reg, ctx.operand_size_in_bits);

		// Use correct register size based on operand size
	bool include_rex_w = (ctx.operand_size_in_bits == 64);

		// mov rax, result_reg (move dividend to RAX)
	auto mov_to_rax = encodeRegToRegInstruction(ctx.result_physical_reg, X64Register::RAX, include_rex_w);
	if (mov_to_rax.rex_prefix != 0) {
		textSectionData.push_back(mov_to_rax.rex_prefix);
	}
	textSectionData.push_back(0x89);
	textSectionData.push_back(mov_to_rax.modrm_byte);

		// Sign extend based on operand size
	if (ctx.operand_size_in_bits == 64) {
			// cqo (sign extend RAX to RDX:RAX)
		std::array<uint8_t, 2> cqoInst = {0x48, 0x99};
		textSectionData.insert(textSectionData.end(), cqoInst.begin(), cqoInst.end());
	} else {
			// cdq (sign extend EAX to EDX:EAX) - 32-bit
		textSectionData.push_back(0x99);
	}

		// idiv divisor_reg (divide RDX:RAX by divisor_reg, quotient in RAX)
	emitOpcodeExtInstruction(0xF7, X64OpcodeExtension::IDIV, divisor_reg, ctx.operand_size_in_bits);

		// mov result_reg, rax (move quotient to result)
	auto mov_from_rax = encodeRegToRegInstruction(X64Register::RAX, ctx.result_physical_reg, include_rex_w);
	if (mov_from_rax.rex_prefix != 0) {
		textSectionData.push_back(mov_from_rax.rex_prefix);
	}
	textSectionData.push_back(0x89);
	textSectionData.push_back(mov_from_rax.modrm_byte);

	regAlloc.release(divisor_reg);
	regAlloc.release(X64Register::RDX);
	storeArithmeticResult(ctx);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleModAssign(const IrInstruction& instruction) {
	reserveDivisionFixedRegisters();
	auto ctx = setupAndLoadArithmeticOperation(instruction, "modulo assignment");
	X64Register divisor_reg = preserveDivisorAcrossRaxMove(ctx.rhs_physical_reg, ctx.result_physical_reg, ctx.operand_size_in_bits);

		// Use correct register size based on operand size
	bool include_rex_w = (ctx.operand_size_in_bits == 64);

		// mov rax, result_reg (move dividend to RAX)
	auto mov_to_rax = encodeRegToRegInstruction(ctx.result_physical_reg, X64Register::RAX, include_rex_w);
	if (mov_to_rax.rex_prefix != 0) {
		textSectionData.push_back(mov_to_rax.rex_prefix);
	}
	textSectionData.push_back(0x89);
	textSectionData.push_back(mov_to_rax.modrm_byte);

		// Sign extend based on operand size
	if (ctx.operand_size_in_bits == 64) {
			// cqo (sign extend RAX to RDX:RAX)
		std::array<uint8_t, 2> cqoInst = {0x48, 0x99};
		textSectionData.insert(textSectionData.end(), cqoInst.begin(), cqoInst.end());
	} else {
			// cdq (sign extend EAX to EDX:EAX) - 32-bit
		textSectionData.push_back(0x99);
	}

		// idiv divisor_reg (divide RDX:RAX by divisor_reg, remainder in RDX)
	emitOpcodeExtInstruction(0xF7, X64OpcodeExtension::IDIV, divisor_reg, ctx.operand_size_in_bits);

		// mov result_reg, rdx (move remainder to result)
	auto mov_from_rdx = encodeRegToRegInstruction(X64Register::RDX, ctx.result_physical_reg, include_rex_w);
	if (mov_from_rdx.rex_prefix != 0) {
		textSectionData.push_back(mov_from_rdx.rex_prefix);
	}
	textSectionData.push_back(0x89);
	textSectionData.push_back(mov_from_rdx.modrm_byte);

	regAlloc.release(divisor_reg);
	regAlloc.release(X64Register::RDX);
	storeArithmeticResult(ctx);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleAndAssign(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "bitwise and assignment");
	emitBinaryOpInstruction(0x21, ctx.rhs_physical_reg, ctx.result_physical_reg, ctx.result_value.size_in_bits.value);
	storeArithmeticResult(ctx);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleOrAssign(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "bitwise or assignment");
	emitBinaryOpInstruction(0x09, ctx.rhs_physical_reg, ctx.result_physical_reg, ctx.result_value.size_in_bits.value);
	storeArithmeticResult(ctx);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleXorAssign(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "bitwise xor assignment");
	emitBinaryOpInstruction(0x31, ctx.rhs_physical_reg, ctx.result_physical_reg, ctx.result_value.size_in_bits.value);
	storeArithmeticResult(ctx);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleShlAssign(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "shift left assignment");

		// If the LHS is in RCX, save it before loading the shift count there.
	relocateLhsOutOfRCX(ctx);

		// Move RHS to CL register
	emitMovRegToReg(ctx.rhs_physical_reg, X64Register::RCX, ctx.result_value.size_in_bits.value);

		// Emit SHL instruction with correct size
	emitOpcodeExtInstruction(0xD3, X64OpcodeExtension::SHL, ctx.result_physical_reg, ctx.result_value.size_in_bits.value);

	storeArithmeticResult(ctx);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleShrAssign(const IrInstruction& instruction) {
	auto ctx = setupAndLoadArithmeticOperation(instruction, "shift right assignment");

		// If the LHS is in RCX, save it before loading the shift count there.
	relocateLhsOutOfRCX(ctx);

		// Move RHS to CL register
	emitMovRegToReg(ctx.rhs_physical_reg, X64Register::RCX, ctx.result_value.size_in_bits.value);

		// Emit SAR instruction with correct size
	emitOpcodeExtInstruction(0xD3, X64OpcodeExtension::SAR, ctx.result_physical_reg, ctx.result_value.size_in_bits.value);

	storeArithmeticResult(ctx);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleAssignment(const IrInstruction& instruction) {
		// Use typed payload format
	const AssignmentOp& op = instruction.getTypedPayload<AssignmentOp>();
	FLASH_LOG(Codegen, Debug, "handleAssignment called");
	TypeCategory lhs_type = op.lhs.typeEnum();
		//int lhs_size_bits = instruction.getOperandAs<int>(2);

		// Special handling for pointer store (assignment through pointer)
	if (op.is_pointer_store) {
			// LHS is a pointer (TempVar), RHS is the value to store
			// Load the pointer into a register
		X64Register ptr_reg = allocateRegisterWithSpilling();
		if (const auto* temp_var = std::get_if<TempVar>(&op.lhs.value)) {
			TempVar ptr_var = *temp_var;
			int32_t ptr_offset = getStackOffsetFromTempVar(ptr_var);
			emitMovFromFrame(ptr_reg, ptr_offset);
		} else {
			throw InternalError("Pointer store LHS must be a TempVar");
			return;
		}

			// Get the value to store
		X64Register value_reg = allocateRegisterWithSpilling();
		int value_size_bytes = op.rhs.size_in_bits.value / 8;

		if (std::holds_alternative<unsigned long long>(op.rhs.value)) {
				// Immediate integer value
			unsigned long long imm_value = std::get<unsigned long long>(op.rhs.value);
			if (value_size_bytes == 8) {
				emitMovImm64(value_reg, imm_value);
			} else {
				moveImmediateToRegister(value_reg, static_cast<int32_t>(imm_value));
			}
		} else if (const auto* d_val = std::get_if<double>(&op.rhs.value)) {
				// Immediate double value
			double double_value = *d_val;
			uint64_t bits = encodeFloatingImmediateBits(double_value, op.rhs.size_in_bits.value);
			emitMovImm64(value_reg, bits);
		} else if (const auto* temp_var_ptr = std::get_if<TempVar>(&op.rhs.value)) {
				// Load from temp var
			TempVar rhs_var = *temp_var_ptr;
			int32_t rhs_offset = getStackOffsetFromTempVar(rhs_var);
			emitMovFromFrameBySize(value_reg, rhs_offset, op.rhs.size_in_bits.value);
		} else {
			throw InternalError("Unsupported RHS type for pointer store");
			return;
		}

			// Store through the pointer: [ptr_reg] = value_reg
		emitStoreToMemory(textSectionData, value_reg, ptr_reg, 0, value_size_bytes);

		regAlloc.release(ptr_reg);
		regAlloc.release(value_reg);
		return;
	}

		// Special handling for function pointer assignment
	if (lhs_type == TypeCategory::FunctionPointer) {
			// Get LHS destination
		int32_t lhs_offset = -1;

		if (const std::optional<VariableKey> lhs_key = variableKeyOf(op.lhs.value); lhs_key.has_value()) {
			const VariableInfo* info = findVariableInfo(*lhs_key);
			if (info != nullptr) {
				lhs_offset = info->offset;
			}
		} else if (const auto* temp_var = std::get_if<TempVar>(&op.lhs.value)) {
			TempVar lhs_var = *temp_var;
			lhs_offset = getStackOffsetFromTempVar(lhs_var);
		}

		if (lhs_offset == -1) {
			throw InternalError("LHS variable not found in function pointer assignment");
			return;
		}

			// Get RHS source (function address or nullptr)
		X64Register source_reg = allocateRegisterWithSpilling();

		if (const std::optional<VariableKey> rhs_key = variableKeyOf(op.rhs.value); rhs_key.has_value()) {
			const VariableInfo* rhs_info = findVariableInfo(*rhs_key);
			if (rhs_info == nullptr) {
				throw InternalError("RHS variable not found in function pointer assignment");
			}
			emitMovFromFrame(source_reg, rhs_info->offset);
		} else if (const auto* temp_var_ptr = std::get_if<TempVar>(&op.rhs.value)) {
			TempVar rhs_var = *temp_var_ptr;
			int32_t rhs_offset = getStackOffsetFromTempVar(rhs_var);

			// Load function address from RHS stack location
			emitMovFromFrame(source_reg, rhs_offset);
		} else if (const auto* ull_val = std::get_if<unsigned long long>(&op.rhs.value)) {
				// RHS is an immediate value (e.g., nullptr = 0)
			unsigned long long rhs_value = *ull_val;
			emitMovImm64(source_reg, rhs_value);
		} else {
			throw InternalError("Unsupported RHS type for function pointer assignment");
		}

		// Store source to LHS stack location (8 bytes for function pointer - always 64-bit)
		emitMovToFrameSized(
			SizedRegister{source_reg, 64, false},  // source: 64-bit register
			SizedStackSlot{lhs_offset, 64, false}  // dest: 64-bit for function pointer
		);
		regAlloc.release(source_reg);

			// Clear any stale register associations for this stack offset
			// This ensures subsequent loads will actually load from memory instead of using stale cached values
		regAlloc.clearStackVariableAssociations(lhs_offset);

		return;
	}

		// Special handling for struct assignment
	if (lhs_type == TypeCategory::Struct) {
			// For struct assignment, we need to copy the entire struct value
			// LHS is the destination (should be a variable name or TempVar)
			// RHS is the source (should be a TempVar from function return, or another variable)

			// Get LHS destination
		int32_t lhs_offset = -1;

		if (const std::optional<VariableKey> lhs_key = variableKeyOf(op.lhs.value); lhs_key.has_value()) {
			const VariableInfo* info = findVariableInfo(*lhs_key);
			if (info != nullptr) {
				lhs_offset = info->offset;
			}
		} else if (const auto* temp_var = std::get_if<TempVar>(&op.lhs.value)) {
			TempVar lhs_var = *temp_var;
			lhs_offset = getStackOffsetFromTempVar(lhs_var);
		}

		if (lhs_offset == -1) {
			throw InternalError("LHS variable not found in struct assignment");
			return;
		}

			// Get RHS source offset
		int32_t rhs_offset = -1;
		if (const std::optional<VariableKey> rhs_key = variableKeyOf(op.rhs.value); rhs_key.has_value()) {
			const VariableInfo* info = findVariableInfo(*rhs_key);
			if (info != nullptr) {
				rhs_offset = info->offset;
			}
		} else if (const auto* temp_var = std::get_if<TempVar>(&op.rhs.value)) {
			TempVar rhs_var = *temp_var;
			rhs_offset = getStackOffsetFromTempVar(rhs_var);
		}

		if (rhs_offset == -1) {
			throw InternalError("RHS variable not found in struct assignment");
			return;
		}

		// Derived-to-base pointer assignment: B* bp = c_ptr where B is a non-primary base of C.
		// The RHS is a pointer (pointer_depth >= 1) so we must add the base-class subobject offset
		// instead of performing a raw struct copy.
		if (op.rhs.pointer_depth.is_pointer() && op.lhs.pointer_depth.is_pointer() &&
			op.rhs.type_index.isStruct() && op.lhs.type_index.isStruct() &&
			op.rhs.type_index != op.lhs.type_index) {
			X64Register ptr_reg = allocateRegisterWithSpilling();
			emitMovFromFrameSized(SizedRegister{ptr_reg, 64, false}, SizedStackSlot{rhs_offset, 64, false});
			emitDerivedToBasePointerAdjust(ptr_reg, op.lhs.type_index, op.rhs.type_index);
			emitMovToFrameSized(SizedRegister{ptr_reg, 64, false}, SizedStackSlot{lhs_offset, 64, false});
			regAlloc.release(ptr_reg);
			return;
		}

		// Pointers to class types have the same scalar representation as other
		// object pointers. Copy the pointer value itself; the pointee's aggregate
		// size and address metadata do not describe the pointer object.
		if (op.lhs.pointer_depth.is_pointer()) {
			X64Register pointer_reg = allocateRegisterWithSpilling();
			emitMovFromFrameSized(
				SizedRegister{pointer_reg, 64, false},
				SizedStackSlot{rhs_offset, 64, false});
			emitMovToFrameSized(
				SizedRegister{pointer_reg, 64, false},
				SizedStackSlot{lhs_offset, 64, false});
			regAlloc.clearStackVariableAssociations(lhs_offset);
			regAlloc.release(pointer_reg);
			return;
		}

			// Get struct size in bytes from TypedValue (round up to handle partial bytes)
		int struct_size_bytes = (op.lhs.size_in_bits.value + 7) / 8;

		// The copy uses RAX directly, outside register allocation. Preserve any
		// dirty arithmetic result before the first aggregate load overwrites it.
		spillAndInvalidateRegisterForManualOverwrite(X64Register::RAX);

			// Copy struct using 8-byte chunks, then handle remaining bytes
		int offset = 0;
		while (offset + 8 <= struct_size_bytes) {
				// Load 8 bytes from RHS: MOV RAX, [RBP + rhs_offset + offset]
			emitMovFromFrameSized(
				SizedRegister{X64Register::RAX, 64, false},
				SizedStackSlot{rhs_offset + offset, 64, false});
				// Store 8 bytes to LHS: MOV [RBP + lhs_offset + offset], RAX
			emitMovToFrameSized(
				SizedRegister{X64Register::RAX, 64, false},
				SizedStackSlot{lhs_offset + offset, 64, false});
			offset += 8;
		}

			// Handle remaining bytes (4, 2, 1)
		if (offset + 4 <= struct_size_bytes) {
			emitMovFromFrameSized(
				SizedRegister{X64Register::RAX, 64, false},
				SizedStackSlot{rhs_offset + offset, 32, false});
			emitMovToFrameSized(
				SizedRegister{X64Register::RAX, 64, false},
				SizedStackSlot{lhs_offset + offset, 32, false});
			offset += 4;
		}
		if (offset + 2 <= struct_size_bytes) {
			emitMovFromFrameSized(
				SizedRegister{X64Register::RAX, 64, false},
				SizedStackSlot{rhs_offset + offset, 16, false});
			emitMovToFrameSized(
				SizedRegister{X64Register::RAX, 64, false},
				SizedStackSlot{lhs_offset + offset, 16, false});
			offset += 2;
		}
		if (offset + 1 <= struct_size_bytes) {
			emitMovFromFrameSized(
				SizedRegister{X64Register::RAX, 64, false},
				SizedStackSlot{rhs_offset + offset, 8, false});
			emitMovToFrameSized(
				SizedRegister{X64Register::RAX, 64, false},
				SizedStackSlot{lhs_offset + offset, 8, false});
		}

		// Propagate holds_address_only metadata from RHS to LHS TempVar.
		// When a pointer-sized struct (e.g. `this`) is assigned into a TempVar,
		// the TempVar also holds an address.  Without this, the call-site emits
		// `lea` (address-of the slot) instead of `mov` (the pointer value) for
		// reference arguments, producing a double-indirection and wrong results.
		if (rhs_offset != -1) {
			auto rhs_indirect_info = getIndirectStackInfo(rhs_offset);
			if (rhs_indirect_info.has_value() && rhs_indirect_info->holds_address_only) {
				TempVar lhs_temp{};
				if (const auto* tv = std::get_if<TempVar>(&op.lhs.value)) {
					lhs_temp = *tv;
				}
				setIndirectStorageInfo(
					lhs_offset,
					rhs_indirect_info->value_type_index,
					rhs_indirect_info->value_size_bits.value,
					rhs_indirect_info->is_rvalue_reference,
					true,
					lhs_temp);
			}
		}
		return;
	}

		// For non-struct types, we need to copy the value from RHS to LHS
		// Get LHS destination
	int32_t lhs_offset = -1;

	if (const std::optional<VariableKey> lhs_key = variableKeyOf(op.lhs.value); lhs_key.has_value()) {
		const VariableInfo* info = findVariableInfo(*lhs_key);
		if (info != nullptr) {
			lhs_offset = info->offset;
		} else {
			FLASH_LOG(Codegen, Error, "LHS variable not found in variables map");
		}
	} else if (std::holds_alternative<TempVar>(op.lhs.value)) {
		TempVar lhs_var = std::get<TempVar>(op.lhs.value);
			// TempVar(0) is a sentinel value indicating an invalid/uninitialized temp variable
			// This can happen with template functions that have reference parameters
			// In this case, the assignment should not have been generated - report error and skip
		if (lhs_var.var_number == 0) {
			FLASH_LOG(Codegen, Error, "Invalid assignment to sentinel TempVar(0) - likely a code generation bug with template reference parameters");
			return;	// Skip this invalid assignment
		}
		lhs_offset = getStackOffsetFromTempVar(lhs_var);
		if (lhs_offset == -1) {
			FLASH_LOG(Codegen, Error, "TempVar LHS with var_number=", lhs_var.var_number, " not found");
		}
	} else if (const auto* ull_val = std::get_if<unsigned long long>(&op.lhs.value)) {
		unsigned long long lhs_value = *ull_val;
		std::ostringstream rhs_str;
		printTypedValue(rhs_str, op.rhs, std::span<const StringHandle>{});
		FLASH_LOG(Codegen, Error, "[Line ", instruction.getLineNumber(), "] LHS is an immediate value (", lhs_value, ") - invalid for assignment. RHS: ", rhs_str.str());
		return;
	} else if (const auto* d_val = std::get_if<double>(&op.lhs.value)) {
		double lhs_value = *d_val;
		std::ostringstream rhs_str;
		printTypedValue(rhs_str, op.rhs, std::span<const StringHandle>{});
		FLASH_LOG(Codegen, Error, "[Line ", instruction.getLineNumber(), "] LHS is an immediate value (", lhs_value, ") - invalid for assignment. RHS: ", rhs_str.str());
		return;
	} else {
		FLASH_LOG(Codegen, Error, "LHS value has completely unexpected type in variant");
		return;
	}

	if (lhs_offset == -1) {
		FLASH_LOG(Codegen, Error, "LHS variable not found in assignment - skipping");
		return;
	}

		// Check if LHS is a reference - if so, we're initializing a reference binding
	auto lhs_ref_info = getIndirectStackInfo(lhs_offset);

		// Debug: check what type LHS is
	if (const auto* string = std::get_if<StringHandle>(&op.lhs.value)) {
		FLASH_LOG(Codegen, Debug, "LHS is string_view: '", *string, "'");
	} else if (const auto* temp_var = std::get_if<TempVar>(&op.lhs.value)) {
		FLASH_LOG(Codegen, Debug, "LHS is TempVar: '", temp_var->var_number, "'");
	} else {
		FLASH_LOG(Codegen, Debug, "LHS is other type");
	}

	FLASH_LOG(Codegen, Debug, "Assignment: lhs_offset=", lhs_offset, ", is_reference=", lhs_ref_info.has_value(), ", lhs.is_reference=", op.lhs.is_reference());

		// Check if LHS is a reference - either from indirect stack storage or from the TypedValue metadata
	bool lhs_is_reference = lhs_ref_info.has_value() || op.lhs.is_reference();

	if (lhs_is_reference) {
			// LHS is a reference variable
			// In C++, references cannot be rebound after initialization
			// Any assignment to a reference should modify the object it refers to (dereference semantics)
			// Example: int x = 10; int& ref = x; ref = 20; // This modifies x, not ref

			// Step 1: Load the address stored in the reference variable (LHS)
		X64Register ref_addr_reg = allocateRegisterWithSpilling();
		emitMovFromFrame(ref_addr_reg, lhs_offset);
		FLASH_LOG(Codegen, Debug, "Reference assignment: Loaded address from reference variable at offset ", lhs_offset);

			// Step 2: Load or compute the value to store (RHS)
		X64Register value_reg = allocateRegisterWithSpilling();

			// Get reference value type and size
		TypeCategory value_type;
		int value_size_bits;
		if (lhs_ref_info.has_value()) {
			value_type = lhs_ref_info->valueType();
			value_size_bits = lhs_ref_info->value_size_bits.value;
		} else {
				// Use TypedValue metadata
			value_type = op.lhs.typeEnum();
			value_size_bits = op.lhs.size_in_bits.value;
		}
		int value_size_bytes = value_size_bits / 8;

		if (const auto* ull_val = std::get_if<unsigned long long>(&op.rhs.value)) {
				// RHS is an immediate value
			uint64_t imm_value = *ull_val;
			FLASH_LOG(Codegen, Debug, "Reference assignment: RHS is immediate value: ", imm_value);
			moveImmediateToRegister(value_reg, imm_value);
		} else if (const std::optional<VariableKey> rhs_key = variableKeyOf(op.rhs.value); rhs_key.has_value()) {
				// RHS is a variable
			const VariableInfo* rhs_info = findVariableInfo(*rhs_key);
			if (rhs_info != nullptr) {
				int32_t rhs_offset = rhs_info->offset;
					// Check if RHS is also a reference (but not address-only)
				auto rhs_ref_info = getIndirectStackInfo(rhs_offset);
				if (rhs_ref_info.has_value() && shouldImplicitlyDeref(rhs_ref_info.value())) {
						// RHS is a reference - dereference it to get the value
					X64Register rhs_addr_reg = allocateRegisterWithSpilling();
					emitMovFromFrame(rhs_addr_reg, rhs_offset);	// Load pointer from reference
					emitMovFromMemory(value_reg, rhs_addr_reg, 0, value_size_bytes);	 // Dereference
					regAlloc.release(rhs_addr_reg);
				} else {
						// RHS is a regular variable - load its value
					emitMovFromFrameSized(
						SizedRegister{value_reg, value_size_bits, isSignedType(value_type)},
						SizedStackSlot{rhs_offset, value_size_bits, isSignedType(value_type)});
				}
			} else {
				FLASH_LOG(Codegen, Error, "RHS variable not found for reference assignment");
				regAlloc.release(ref_addr_reg);
				regAlloc.release(value_reg);
				return;
			}
		} else if (std::holds_alternative<TempVar>(op.rhs.value)) {
				// RHS is a TempVar
			TempVar rhs_var = std::get<TempVar>(op.rhs.value);
			FLASH_LOG(Codegen, Debug, "Reference assignment: RHS is TempVar: '", rhs_var.var_number, "'");
			int32_t rhs_offset = getStackOffsetFromTempVar(rhs_var);
				// Check if RHS is a reference (but not address-only)
			auto rhs_ref_info = getIndirectStackInfo(rhs_offset);
			if (rhs_ref_info.has_value() && shouldImplicitlyDeref(rhs_ref_info.value())) {
					// RHS is a reference - dereference it
				X64Register rhs_addr_reg = allocateRegisterWithSpilling();
				emitMovFromFrame(rhs_addr_reg, rhs_offset);
				emitMovFromMemory(value_reg, rhs_addr_reg, 0, value_size_bytes);
				regAlloc.release(rhs_addr_reg);
			} else {
					// Load value from TempVar
				emitMovFromFrameSized(
					SizedRegister{value_reg, value_size_bits, isSignedType(value_type)},
					SizedStackSlot{rhs_offset, value_size_bits, isSignedType(value_type)});
			}
		} else {
			FLASH_LOG(Codegen, Error, "Unsupported RHS type for reference assignment");
			regAlloc.release(ref_addr_reg);
			regAlloc.release(value_reg);
			return;
		}

			// Step 3: Store the value to the address pointed to by the reference (dereference and store)
		emitStoreToMemory(textSectionData, value_reg, ref_addr_reg, 0, value_size_bytes);
		FLASH_LOG(Codegen, Debug, "Reference assignment: Stored value to dereferenced address");

		regAlloc.release(ref_addr_reg);
		regAlloc.release(value_reg);

		return;	// Done with reference assignment
	}

	// For non-reference LHS, proceed with normal assignment
	// Get RHS source
	TypeCategory rhs_type = op.rhs.typeEnum();
	const bool rhs_contains_address = op.rhs.storage == ValueStorage::ContainsAddress;
	const bool treat_rhs_as_float =
		is_floating_point_type(rhs_type) &&
		!rhs_contains_address;
	X64Register source_reg = X64Register::Count;
	bool release_source_reg = false;
	auto allocateSourceRegister = [&]() {
		source_reg = allocateRegisterWithSpilling();
		release_source_reg = true;
		return source_reg;
	};
	std::optional<IndirectStorageInfo> copied_indirect_info;
	TempVar lhs_temp_for_metadata{};
	if (std::holds_alternative<TempVar>(op.lhs.value)) {
		lhs_temp_for_metadata = std::get<TempVar>(op.lhs.value);
	}

		// Load RHS value into a register
	if (const std::optional<VariableKey> rhs_key = variableKeyOf(op.rhs.value); rhs_key.has_value()) {
		const VariableInfo* rhs_info = findVariableInfo(*rhs_key);
		if (rhs_info != nullptr) {
			int32_t rhs_offset = rhs_info->offset;

			// Check if RHS is a reference - if so, dereference it unless this
			// assignment is explicitly copying an address.
			auto rhs_ref_info = getIndirectStackInfo(rhs_offset);
			if (rhs_ref_info.has_value() &&
				((!rhs_contains_address &&
				  (!op.dereference_rhs_references || rhs_ref_info->holds_address_only)) ||
				 op.propagate_rhs_address_metadata)) {
				// Propagate indirect/address-only metadata to the LHS TempVar in three cases:
				// 1. dereference_rhs_references == false: explicit pointer copy (existing behaviour).
				// 2. holds_address_only == true: even when dereference_rhs_references is true,
				//    an address-only slot is never implicitly dereferenced, so the pointer value
				//    is copied as-is and the LHS must inherit the holds_address_only flag.
				//    Without this, `assign %t = %this` would leave %t without the flag and the
				//    call-site would emit `lea` (address of slot) instead of `mov` (pointer value).
				// 3. propagate_rhs_address_metadata == true: the IR producer explicitly marked
				//    this as an address copy whose indirect metadata must follow the payload.
				copied_indirect_info = rhs_ref_info;
			}
			if (rhs_ref_info.has_value() &&
				op.dereference_rhs_references &&
				!rhs_contains_address &&
				shouldImplicitlyDeref(rhs_ref_info.value())) {
					// RHS is a reference - load pointer and dereference
				X64Register ptr_reg = allocateRegisterWithSpilling();
				emitMovFromFrame(ptr_reg, rhs_offset);  // Load the pointer
					// Dereference to get the value
				int value_size_bytes = rhs_ref_info->value_size_bits.value / 8;
				emitMovFromMemory(ptr_reg, ptr_reg, 0, value_size_bytes);
				source_reg = ptr_reg;
				release_source_reg = true;
			} else if (treat_rhs_as_float) {
				source_reg = allocateXMMRegisterWithSpilling();
				release_source_reg = true;
				bool is_float = (rhs_type == TypeCategory::Float);
				emitFloatMovFromFrame(source_reg, rhs_offset, is_float);
			} else {
				allocateSourceRegister();
					// Load from RHS stack location: source (sized stack slot) -> dest (64-bit register)
				emitMovFromFrameSized(
					SizedRegister{source_reg, 64, false},  // dest: 64-bit register
					SizedStackSlot{rhs_offset, op.rhs.size_in_bits.value, isSignedType(rhs_type)}  // source: sized stack slot
				);
			}
		}
	} else if (std::holds_alternative<TempVar>(op.rhs.value)) {
		TempVar rhs_var = std::get<TempVar>(op.rhs.value);
		int32_t rhs_offset = getStackOffsetFromTempVar(rhs_var);

			// Check if RHS is a reference - if so, dereference it
		auto rhs_ref_info = getIndirectStackInfo(rhs_offset);

		if (rhs_ref_info.has_value() &&
			op.dereference_rhs_references &&
			!rhs_contains_address &&
			shouldImplicitlyDeref(rhs_ref_info.value())) {
				// RHS is a reference - load pointer and dereference
			X64Register ptr_reg = allocateRegisterWithSpilling();
			emitMovFromFrame(ptr_reg, rhs_offset);  // Load the pointer
				// Dereference to get the value
			int value_size_bytes = rhs_ref_info->value_size_bits.value / 8;
			emitMovFromMemory(ptr_reg, ptr_reg, 0, value_size_bytes);
			source_reg = ptr_reg;
			release_source_reg = true;
		} else {
			if (rhs_ref_info.has_value() &&
				((!rhs_contains_address &&
				  (!op.dereference_rhs_references || rhs_ref_info->holds_address_only)) ||
				 op.propagate_rhs_address_metadata)) {
				copied_indirect_info = rhs_ref_info;
			}
			if (auto rhs_reg = regAlloc.tryGetStackVariableRegister(rhs_offset); rhs_reg.has_value()) {
				// Check if the value is already in a register
				source_reg = rhs_reg.value();
			} else {
				if (treat_rhs_as_float) {
					source_reg = allocateXMMRegisterWithSpilling();
					release_source_reg = true;
					bool is_float = (rhs_type == TypeCategory::Float);
					emitFloatMovFromFrame(source_reg, rhs_offset, is_float);
				} else {
					allocateSourceRegister();
					// Load from RHS stack location: source (sized stack slot) -> dest (64-bit register)
					emitMovFromFrameSized(
						SizedRegister{source_reg, 64, false},  // dest: 64-bit register
						SizedStackSlot{rhs_offset, op.rhs.size_in_bits.value, isSignedType(rhs_type)}  // source: sized stack slot
					);
				}
			}
		}
	} else if (const auto* ull_val = std::get_if<unsigned long long>(&op.rhs.value)) {
			// RHS is an immediate value
		unsigned long long rhs_value = *ull_val;
		allocateSourceRegister();
		emitMovImm64(source_reg, rhs_value);
	} else if (std::holds_alternative<double>(op.rhs.value)) {
			// RHS is a floating-point immediate value
		double double_value = std::get<double>(op.rhs.value);
			// Allocate an XMM register and load the double into it
		source_reg = allocateXMMRegisterWithSpilling();
		release_source_reg = true;
			// NumericLiteralNode stores floating values as double regardless of
			// the literal's semantic type. Encode the destination width before
			// moving the immediate into the XMM register.
		uint64_t bits = encodeFloatingImmediateBits(double_value, op.rhs.size_in_bits.value);
			// Load bits into a general-purpose register first
		X64Register bits_reg = allocateRegisterWithSpilling();
		emitMovImm64(bits_reg, bits);
		// Move from GPR to XMM register using movq instruction
		emitMovqGprToXmm(bits_reg, source_reg);
		regAlloc.release(bits_reg);
	}

		// Store source register to LHS stack location
	if (source_reg == X64Register::Count) {
		throw InternalError("Assignment RHS did not produce a source register");
	}
		// Check if LHS is a reference parameter that needs dereferencing
	auto ref_info = getIndirectStackInfo(lhs_offset);
	if (ref_info.has_value()) {
			// LHS is a reference - need to dereference it before storing
			// First, load the pointer (reference address) into a temporary register
		X64Register ptr_reg = allocateRegisterWithSpilling();
		emitMovFromFrame(ptr_reg, lhs_offset);

			// Now store the value to the address pointed to by ptr_reg
		int value_size_bits = ref_info->value_size_bits.value;
		int size_bytes = value_size_bits / 8;

		if (treat_rhs_as_float) {
				// For floating-point, use SSE store instruction helper
			bool is_float = (rhs_type == TypeCategory::Float);
			auto store_inst = generateFloatMovToMemory(source_reg, ptr_reg, is_float);
			textSectionData.insert(textSectionData.end(), store_inst.op_codes.begin(),
								   store_inst.op_codes.begin() + store_inst.size_in_bytes);
		} else {
				// For integer types, use the existing emitStoreToMemory helper
			emitStoreToMemory(textSectionData, source_reg, ptr_reg, 0, size_bytes);
		}

			// Release the pointer register
		regAlloc.release(ptr_reg);
	} else {
			// Normal (non-reference) assignment - store directly to stack location
		if (treat_rhs_as_float) {
			bool is_float = (rhs_type == TypeCategory::Float);
			emitFloatMovToFrame(source_reg, lhs_offset, is_float);
		} else {
			emitMovToFrameSized(
				SizedRegister{source_reg, 64, false},  // source: 64-bit register
				SizedStackSlot{lhs_offset, op.lhs.size_in_bits.value, isSignedType(lhs_type)}  // dest: sized stack slot
			);
		}

		// Clear any stale register associations for this stack offset
		regAlloc.clearStackVariableAssociations(lhs_offset);
		if (copied_indirect_info.has_value()) {
			setIndirectStorageInfo(
				lhs_offset,
				copied_indirect_info->value_type_index,
				copied_indirect_info->value_size_bits.value,
				copied_indirect_info->is_rvalue_reference,
				copied_indirect_info->holds_address_only,
				lhs_temp_for_metadata);
		}
	}
	if (release_source_reg) {
		regAlloc.release(source_reg);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleLabel(const IrInstruction& instruction) {
	// Label instruction: mark a position in code for jumps
	assert(instruction.hasTypedPayload() && "Label instruction must use typed payload");
	const auto& label_op = instruction.getTypedPayload<LabelOp>();
	const StringHandle label_handle = label_op.getLabelName();

	// Store the current code offset for this label. Branches reference the
	// label's handle, not its spelling: re-interning the name here can pick a
	// different handle when two call sites emitted the same text.
	uint32_t label_offset = static_cast<uint32_t>(textSectionData.size());

	// Track label positions for later resolution
	label_positions_.try_emplace(label_handle, label_offset);

	// Flush at the label entry before any bridge code uses scratch registers.
	// Jumps target the label offset recorded above, so these spills remain part of
	// the label entry path instead of being skipped by control-flow transfers.
	flushAllDirtyRegisters();

	// Release all register allocations at merge points (labels).
	// Different execution paths may have left different values in registers,
	// so we can't trust that a register still holds a particular variable.
	regAlloc.reset();

	if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
		auto bridge_it = catch_return_bridges_.find(label_handle);
		if (bridge_it != catch_return_bridges_.end()) {
			const CatchReturnBridge& bridge = bridge_it->second;
			emitMovFromFrameBySize(X64Register::RCX, bridge.flag_slot_offset, 64);
			emitTestRegReg(X64Register::RCX);

			textSectionData.push_back(0x0F);
			textSectionData.push_back(0x84);
			uint32_t skip_patch = static_cast<uint32_t>(textSectionData.size());
			textSectionData.push_back(0x00);
			textSectionData.push_back(0x00);
			textSectionData.push_back(0x00);
			textSectionData.push_back(0x00);

			if (in_catch_funclet_ && current_catch_continuation_label_.isValid()) {
				StringHandle fixup_handle = getOrCreateCatchContinuationFixupLabel(current_catch_continuation_label_);
				emitLeaLabelAddress(X64Register::RAX, fixup_handle);
				emitAddRSP(32);
				emitPopReg(X64Register::RBP);
				emitRet();
			} else {
				emitXorRegReg(X64Register::RCX);
				emitMovToFrame(X64Register::RCX, bridge.flag_slot_offset, 64);
				if (currentFunctionHasCatchParentReturnValue()) {
					emitRestorePendingCatchParentReturnValue(bridge.return_slot_offset);
				}
				if (current_function_realigns_rbp_) {
					realign_epilogue_add_rsp_patches_.push_back(static_cast<uint32_t>(textSectionData.size()));
					textSectionData.push_back(0x48);
					textSectionData.push_back(0x81);
					textSectionData.push_back(0xC4);
					textSectionData.push_back(0x00);
					textSectionData.push_back(0x00);
					textSectionData.push_back(0x00);
					textSectionData.push_back(0x00);
				} else {
					emitMovRegReg(X64Register::RSP, X64Register::RBP);
				}
				emitPopReg(X64Register::RBP);
				emitRet();
			}

			uint32_t skip_target = static_cast<uint32_t>(textSectionData.size());
			int32_t rel = static_cast<int32_t>(skip_target) - static_cast<int32_t>(skip_patch + 4);
			textSectionData[skip_patch + 0] = static_cast<uint8_t>(rel & 0xFF);
			textSectionData[skip_patch + 1] = static_cast<uint8_t>((rel >> 8) & 0xFF);
			textSectionData[skip_patch + 2] = static_cast<uint8_t>((rel >> 16) & 0xFF);
			textSectionData[skip_patch + 3] = static_cast<uint8_t>((rel >> 24) & 0xFF);
		}
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleBranch(const IrInstruction& instruction) {
		// Unconditional branch: jmp label
	assert(instruction.hasTypedPayload() && "Branch instruction must use typed payload");
	const auto& branch_op = instruction.getTypedPayload<BranchOp>();
	StringHandle target_label = branch_op.getTargetLabel();
		// Flush all dirty registers before branching
	flushAllDirtyRegisters();

	emitJmpToLabel(target_label);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleLoopBegin(const IrInstruction& instruction) {
		// LoopBegin marks the start of a loop and provides labels for break/continue
	assert(instruction.hasTypedPayload() && "LoopBegin must use typed payload");
	const auto& op = instruction.getTypedPayload<LoopBeginOp>();
		//StringHandle loop_start_label = op.loop_start_label;
	StringHandle loop_end_label = op.loop_end_label;
	StringHandle loop_increment_label = op.loop_increment_label;

		// Push loop context onto stack for break/continue handling
	loop_context_stack_.push_back({loop_end_label, loop_increment_label, op.kind});

		// Flush all dirty registers at loop boundaries
	flushAllDirtyRegisters();
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleLoopEnd(const IrInstruction& instruction) {
		// LoopEnd marks the end of a loop
	assert(instruction.getOperandCount() == 0 && "LoopEnd must have 0 operands");

		// Pop loop context from stack
	if (!loop_context_stack_.empty()) {
		loop_context_stack_.pop_back();
	}

		// Flush all dirty registers at loop boundaries
	flushAllDirtyRegisters();
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleBreak(const IrInstruction& instruction) {
		// Break: unconditional jump to loop end label
	assert(instruction.getOperandCount() == 0 && "Break must have 0 operands");
	assert(!loop_context_stack_.empty() && "Break must be inside a loop");

	auto& loop_context = loop_context_stack_.back();
	auto target_label = loop_context.loop_end_label;

		// Flush all dirty registers before branching
	flushAllDirtyRegisters();

		// Generate JMP instruction to loop end
	textSectionData.push_back(0xE9); // JMP rel32

		// Store position where we need to patch the offset
	uint32_t patch_position = static_cast<uint32_t>(textSectionData.size());

		// Add placeholder offset (will be patched later)
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);

		// Record this branch for later patching
	pending_branches_.push_back({target_label, patch_position});
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleContinue(const IrInstruction& instruction) {
		// Continue: unconditional jump to loop increment label
	assert(instruction.getOperandCount() == 0 && "Continue must have 0 operands");
	auto loop_context = std::find_if(loop_context_stack_.rbegin(), loop_context_stack_.rend(), [](const LoopContext& context) {
		return context.kind == LoopConstructKind::Iteration;
	});
	assert(loop_context != loop_context_stack_.rend() && "Continue must be inside a loop");
	auto target_label = loop_context->loop_increment_label;

		// Flush all dirty registers before branching
	flushAllDirtyRegisters();

		// Generate JMP instruction to loop increment
	textSectionData.push_back(0xE9); // JMP rel32

		// Store position where we need to patch the offset
	uint32_t patch_position = static_cast<uint32_t>(textSectionData.size());

		// Add placeholder offset (will be patched later)
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);

		// Record this branch for later patching
	pending_branches_.push_back({target_label, patch_position});
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleArrayAccess(const IrInstruction& instruction) {
	assert(instruction.hasTypedPayload() && "ArrayAccess without typed payload - should not happen");

		// Flush all registers to memory before array access
		// This ensures any previously computed values in registers are saved
	flushAllDirtyRegisters();

	const ArrayAccessOp& op = std::any_cast<const ArrayAccessOp&>(instruction.getTypedPayload());

	TempVar result_var = op.result;
	int element_size_bits = op.element_size_in_bits;
	int element_size_bytes = element_size_bits / 8;
	TypeCategory element_type = op.elementType();
	bool is_floating_point = (element_type == TypeCategory::Float || element_type == TypeCategory::Double);
	bool is_float = (element_type == TypeCategory::Float);
	bool is_struct = is_struct_type(element_type) && !op.element_pointer_depth.is_pointer();

		// Phase 5 Optimization: Use value category metadata for LEA vs MOV decision
		// For struct types, always use LEA (original behavior)
		// For primitive lvalues, we could use LEA but need to handle dereferencing correctly
		// For now, only optimize struct types to avoid breaking existing code
	bool result_is_lvalue = isTempVarLValue(result_var);
	bool optimize_lea = is_struct;  // Conservative: only struct types for now

	FLASH_LOG_FORMAT(Codegen, Debug,
					 "ArrayAccess: is_struct={} is_lvalue={} optimize_lea={}",
					 is_struct, result_is_lvalue, optimize_lea);

		// For floating-point, we'll use XMM0 for the loaded value
		// For integers and struct addresses, we allocate a general-purpose register
	X64Register base_reg = allocateRegisterWithSpilling();

		// Get the array base address (from stack or register)
	int64_t array_base_offset = 0;
	bool base_holds_address = op.base_holds_address;	// Use the IR's storage representation flag.
	StringHandle array_name_handle;
	std::string_view array_name_view;

	if (const auto* string_ptr = std::get_if<StringHandle>(&op.array)) {
		array_name_handle = *string_ptr;
		array_name_view = StringTable::getStringView(array_name_handle);
	} else if (const auto* local_id = std::get_if<LocalVarId>(&op.array)) {
		array_base_offset = getVariableOffsetOrThrow(*local_id, "handleArrayAccess local array base");
	} else if (const auto* temp_var = std::get_if<TempVar>(&op.array)) {
		TempVar array_temp_var = *temp_var;
		array_base_offset = getStackOffsetFromTempVar(array_temp_var);
	}

		// Check if this is a member array access (object.member format)
	bool is_member_array = false;
	std::string_view object_name;
	std::string_view member_name;
	int64_t member_offset = op.member_offset;  // Get from payload

	bool is_global_array_access = false;
	StringHandle global_array_name;
	auto emitGlobalArrayBaseAddress = [&](bool load_pointer_from_global) {
		uint32_t reloc_offset = emitLeaRipRelative(base_reg);
		pending_global_relocations_.push_back({reloc_offset, global_array_name, IMAGE_REL_AMD64_REL32});
		if (load_pointer_from_global) {
			emitLoadFromAddressInReg(textSectionData, base_reg, base_reg, sizeof(void*));
		}
	};

	auto emitElementLoadWhenNotLea = [&]() {
		if (is_floating_point) {
			emitFloatLoadFromAddressInReg(textSectionData, X64Register::XMM0, base_reg, is_float);
		} else {
			emitLoadFromAddressInReg(textSectionData, base_reg, base_reg, element_size_bytes);
		}
	};

	if (!array_name_view.empty()) {
		is_member_array = array_name_view.find('.') != std::string::npos;
		if (is_member_array) {
				// Parse object.member
			size_t dot_pos = array_name_view.find('.');
			object_name = array_name_view.substr(0, dot_pos);
			member_name = array_name_view.substr(dot_pos + 1);
				// Update array_base_offset to point to the object
			StringHandle object_name_handle = StringTable::getOrInternStringHandle(object_name);
			if (auto object_offset = findIdentifierStackOffset(object_name_handle); object_offset.has_value()) {
				array_base_offset = object_offset.value();
			} else if (isGlobalVariable(object_name_handle)) {
				is_global_array_access = true;
				global_array_name = object_name_handle;
			} else {
				throw InternalError("Member array base object not found in scope or globals");
			}

		} else {
				// Regular array/pointer - get offset directly
			if (auto array_offset = findIdentifierStackOffset(array_name_handle); array_offset.has_value()) {
				array_base_offset = array_offset.value();
			} else if (isGlobalVariable(array_name_handle)) {
				is_global_array_access = true;
				global_array_name = array_name_handle;
			} else {
				throw InternalError("Array base not found in scope or globals");
			}
		}
	}

		// Get the result storage location
	int64_t result_offset = getStackOffsetFromTempVar(result_var);

		// Handle index value from TypedValue
	if (std::holds_alternative<unsigned long long>(op.index.value)) {
			// Constant index
		uint64_t index_value = std::get<unsigned long long>(op.index.value);

		if (is_global_array_access) {
			emitGlobalArrayBaseAddress(base_holds_address);

			int64_t offset_bytes = member_offset + (index_value * element_size_bytes);
			if (offset_bytes != 0) {
				emitAddImmToReg(textSectionData, base_reg, offset_bytes);
			}

			if (!optimize_lea) {
				emitElementLoadWhenNotLea();
			}
		} else if (base_holds_address) {
				// Base holds an address: load it, then add the member and index
				// offsets. member_offset is 0 for a plain pointer array.
			emitMovFromFrame(base_reg, array_base_offset);

			int64_t offset_bytes = member_offset + (index_value * element_size_bytes);
			if (offset_bytes != 0) {
				emitAddImmToReg(textSectionData, base_reg, offset_bytes);
			}

				// Phase 5: Use optimize_lea for LEA vs MOV decision
				// For struct types or lvalues, keep the address in base_reg
				// For primitive prvalues, load the value
			if (!optimize_lea) {
				emitElementLoadWhenNotLea();
			}
		} else {
				// Array is a regular variable - use direct stack offset
			int64_t element_offset = array_base_offset + member_offset + (index_value * element_size_bytes);

				// Phase 5: Use optimize_lea for LEA vs MOV decision
			if (optimize_lea) {
					// For struct types or lvalues, compute the address using LEA
				emitLeaFromFrame(base_reg, static_cast<int32_t>(element_offset));
			} else {
					// Load from [RBP + offset] with appropriate instruction
				if (is_floating_point) {
					emitFloatMovFromFrame(X64Register::XMM0, static_cast<int32_t>(element_offset), is_float);
				} else {
					emitMovFromFrameSized(
						SizedRegister{base_reg, 64, false},
						SizedStackSlot{static_cast<int32_t>(element_offset), element_size_bits, isSignedType(op.elementType())});
				}
			}
		}
	} else if (std::holds_alternative<TempVar>(op.index.value)) {
			// Variable index - need to compute address at runtime
		TempVar index_var = std::get<TempVar>(op.index.value);
		int64_t index_var_offset = getStackOffsetFromTempVar(index_var);

			// Allocate a second register for the index, excluding base_reg to avoid conflicts
		X64Register index_reg = allocateRegisterWithSpilling(base_reg);
		FLASH_LOG_FORMAT(Codegen, Debug, "ArrayAccess TempVar: base_reg={}, index_reg={}, array_base_offset={}, index_var_offset={}",
						 static_cast<int>(base_reg), static_cast<int>(index_reg), array_base_offset, index_var_offset);

		if (is_global_array_access) {
			emitGlobalArrayBaseAddress(base_holds_address);
			if (member_offset != 0) {
				emitAddImmToReg(textSectionData, base_reg, member_offset);
			}

			bool is_signed = isSignedType(op.index.typeEnum());
			emitMovFromFrameSized(
				SizedRegister{index_reg, 64, false},
				SizedStackSlot{static_cast<int32_t>(index_var_offset), op.index.size_in_bits.value, is_signed});
			emitMultiplyRegByElementSize(textSectionData, index_reg, element_size_bytes);
			emitAddRegs(textSectionData, base_reg, index_reg);

			if (!optimize_lea) {
				emitElementLoadWhenNotLea();
			}
		} else if (base_holds_address) {
				// Array is a pointer/temp var, or member array of a pointer object (like this.values[i])
			emitMovFromFrame(base_reg, array_base_offset);

				// Add member offset for pointer objects (e.g., this->member)
			if (member_offset != 0) {
				emitAddImmToReg(textSectionData, base_reg, member_offset);
			}

				// Load index with proper sign extension based on index type
			bool is_signed = isSignedType(op.index.typeEnum());
			emitMovFromFrameSized(
				SizedRegister{index_reg, 64, false},
				SizedStackSlot{static_cast<int32_t>(index_var_offset), op.index.size_in_bits.value, is_signed});
			emitMultiplyRegByElementSize(textSectionData, index_reg, element_size_bytes);
			emitAddRegs(textSectionData, base_reg, index_reg);

				// Phase 5: Use optimize_lea for LEA vs MOV decision
				// For struct types or lvalues, keep the address in base_reg
				// For primitive prvalues, load the value
			if (!optimize_lea) {
				emitElementLoadWhenNotLea();
			}
		} else {
				// Array is a regular variable
				// Load index with proper sign extension based on index type
			bool is_signed = isSignedType(op.index.typeEnum());
			emitMovFromFrameSized(
				SizedRegister{index_reg, 64, false},
				SizedStackSlot{static_cast<int32_t>(index_var_offset), op.index.size_in_bits.value, is_signed});
			emitMultiplyRegByElementSize(textSectionData, index_reg, element_size_bytes);

			int64_t combined_offset = array_base_offset + member_offset;
			emitLeaFromFrame(base_reg, static_cast<int32_t>(combined_offset));
			emitAddRegs(textSectionData, base_reg, index_reg);

				// Phase 5: Use optimize_lea for LEA vs MOV decision
				// For struct types or lvalues, keep the address in base_reg
				// For primitive prvalues, load the value
			if (!optimize_lea) {
				if (is_floating_point) {
					emitFloatLoadFromAddressInReg(textSectionData, X64Register::XMM0, base_reg, is_float);
				} else {
					emitLoadFromAddressInReg(textSectionData, base_reg, base_reg, element_size_bytes);
				}
			}
		}

			// Release the index register
		regAlloc.release(index_reg);
	} else if (std::holds_alternative<StringHandle>(op.index.value) || std::holds_alternative<LocalVarId>(op.index.value)) {
			// Variable index stored as identifier or local id
		const VariableKey index_key = variableKeyOf(op.index.value).value();
		const VariableInfo* index_info = findVariableInfo(index_key);
		assert(index_info != nullptr && "Index variable not found");
		int64_t index_var_offset = index_info->offset;
		SizeInBits index_size_in_bits = getStackVariableLoadSizeBits(index_key);

			// Allocate a second register for the index
		X64Register index_reg = allocateRegisterWithSpilling();

		if (is_global_array_access) {
			emitGlobalArrayBaseAddress(base_holds_address);
			if (member_offset != 0) {
				emitAddImmToReg(textSectionData, base_reg, member_offset);
			}
		} else if (base_holds_address) {
				// Array is a pointer/temp var, or member array of a pointer object
			emitMovFromFrame(base_reg, array_base_offset);

				// Add member offset for pointer objects (e.g., this->member)
			if (member_offset != 0) {
				emitAddImmToReg(textSectionData, base_reg, member_offset);
			}
		} else {
			int64_t combined_offset = array_base_offset + member_offset;
			emitLeaFromFrame(base_reg, static_cast<int32_t>(combined_offset));
		}

			// Load index into index_reg with proper sign extension based on index type
		bool is_signed = isSignedType(op.index.typeEnum());
		emitMovFromFrameSized(
			SizedRegister{index_reg, 64, false},
			SizedStackSlot{static_cast<int32_t>(index_var_offset), index_size_in_bits, is_signed});

		emitMultiplyRegByElementSize(textSectionData, index_reg, element_size_bytes);
		emitAddRegs(textSectionData, base_reg, index_reg);

			// Phase 5: Use optimize_lea for LEA vs MOV decision
			// For struct types or lvalues, keep the address in base_reg
			// For primitive prvalues, load the value
		if (!optimize_lea) {
			if (is_floating_point) {
				emitFloatLoadFromAddressInReg(textSectionData, X64Register::XMM0, base_reg, is_float);
			} else {
				emitLoadFromAddressInReg(textSectionData, base_reg, base_reg, element_size_bytes);
			}
		}

			// Release the index register
		regAlloc.release(index_reg);
	}

		// Store result in temp variable's stack location
	if (is_floating_point) {
		emitFloatMovToFrame(X64Register::XMM0, static_cast<int32_t>(result_offset), is_float);
	} else {
		emitMovToFrameSized(
			SizedRegister{base_reg, 64, false},	// source: 64-bit register
			SizedStackSlot{static_cast<int32_t>(result_offset), 64, false}  // dest: 64-bit
		);
	}

		// Phase 5: Mark the result temp var as holding a pointer/reference when using LEA
		// This allows subsequent operations to properly handle the address
	if (optimize_lea) {
		setReferenceInfo(result_offset, TypeIndex{0, element_type}, element_size_bits, false, result_var);
	}

		// Release the base register
	regAlloc.release(base_reg);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleArrayElementAddress(const IrInstruction& instruction) {
		// Flush dirty registers to ensure index values are in memory
	flushAllDirtyRegisters();

		// Try typed payload first
	if (instruction.hasTypedPayload()) {
		const ArrayElementAddressOp& op = std::any_cast<const ArrayElementAddressOp&>(instruction.getTypedPayload());

		TempVar result_var = op.result;
		int element_size_bits = op.element_size_in_bits;
		int element_size_bytes = element_size_bits / 8;
		bool base_holds_address = op.base_holds_address;

			// Get the array base address
		int64_t array_base_offset = 0;
		if (const auto* string = std::get_if<StringHandle>(&op.array)) {
			StringHandle array_name_handle = *string;
			const VariableInfo* array_info = findVariableInfo(array_name_handle);
			if (array_info == nullptr) {
				throw InternalError("Array element address base not found in scope");
			}
			array_base_offset = array_info->offset;
		} else if (const auto* local_id = std::get_if<LocalVarId>(&op.array)) {
			array_base_offset = getVariableOffsetOrThrow(*local_id, "handleArrayElementAddress local base");
			// The IR builder records whether the base operand holds an address.
		} else if (const auto* temp_var = std::get_if<TempVar>(&op.array)) {
			TempVar array_temp = *temp_var;
			array_base_offset = getStackOffsetFromTempVar(array_temp);
		}

			// Get result storage location
		int64_t result_offset = getStackOffsetFromTempVar(result_var);

			// Handle constant or variable index
		if (std::holds_alternative<unsigned long long>(op.index.value)) {
			uint64_t index_value = std::get<unsigned long long>(op.index.value);

			if (base_holds_address) {
					// Array is a pointer/reference - load it first, then add offset
				emitMovFromFrame(X64Register::RAX, array_base_offset);

					// Add element offset to pointer
				int64_t offset_bytes = index_value * element_size_bytes;
				if (offset_bytes != 0) {
					emitAddImmToReg(textSectionData, X64Register::RAX, offset_bytes);
				}
			} else {
					// Array is a regular variable - use direct stack offset
				int64_t element_offset = array_base_offset + (index_value * element_size_bytes);

					// LEA RAX, [RBP + element_offset]
				textSectionData.push_back(0x48); // REX.W
				textSectionData.push_back(0x8D); // LEA r64, m

				if (element_offset >= -128 && element_offset <= 127) {
					textSectionData.push_back(0x45); // ModR/M: [RBP + disp8], RAX
					textSectionData.push_back(static_cast<uint8_t>(element_offset));
				} else {
					textSectionData.push_back(0x85); // ModR/M: [RBP + disp32], RAX
					uint32_t offset_u32 = static_cast<uint32_t>(static_cast<int32_t>(element_offset));
					textSectionData.push_back(offset_u32 & 0xFF);
					textSectionData.push_back((offset_u32 >> 8) & 0xFF);
					textSectionData.push_back((offset_u32 >> 16) & 0xFF);
					textSectionData.push_back((offset_u32 >> 24) & 0xFF);
				}
			}
		} else if (std::holds_alternative<TempVar>(op.index.value)) {
			TempVar index_var = std::get<TempVar>(op.index.value);
			int64_t index_offset = getStackOffsetFromTempVar(index_var);

				// Load index: source (sized stack slot) -> dest (64-bit RCX)
			emitMovFromFrameSized(
				SizedRegister{X64Register::RCX, 64, false},	// dest: 64-bit register
				SizedStackSlot{static_cast<int32_t>(index_offset), op.index.size_in_bits.value, isSignedType(op.index.typeEnum())}  // source: index from stack
			);

				// Multiply index by element size
			emitMultiplyRCXByElementSize(textSectionData, element_size_bytes);

			if (base_holds_address) {
					// Array is a pointer/reference - load the pointer value first
				emitMovFromFrame(X64Register::RAX, array_base_offset);
			} else {
				// Load address of array base into RAX
				emitLeaFromFrame(X64Register::RAX, array_base_offset);
			}

				// Add offset to get final address
			emitAddRAXRCX(textSectionData);
		} else if (std::holds_alternative<StringHandle>(op.index.value) || std::holds_alternative<LocalVarId>(op.index.value)) {
				// Handle identifier or local id as index
			const VariableKey index_key = variableKeyOf(op.index.value).value();
			const VariableInfo* index_info = findVariableInfo(index_key);
			if (index_info == nullptr) {
				throw InternalError("Index variable not found in scope");
				return;
			}
			int64_t index_offset = index_info->offset;
			SizeInBits index_size_in_bits = getStackVariableLoadSizeBits(index_key);

				// Load index: source (sized stack slot) -> dest (64-bit RCX)
			emitMovFromFrameSized(
				SizedRegister{X64Register::RCX, 64, false},	// dest: 64-bit register
				SizedStackSlot{static_cast<int32_t>(index_offset), index_size_in_bits, isSignedType(op.index.typeEnum())}  // source: index from stack
			);

				// Multiply index by element size
			emitMultiplyRCXByElementSize(textSectionData, element_size_bytes);

			if (base_holds_address) {
					// Array is a pointer/reference - load the pointer value first
				emitMovFromFrame(X64Register::RAX, array_base_offset);
			} else {
				// Load address of array base into RAX
				emitLeaFromFrame(X64Register::RAX, array_base_offset);
			}

				// Add offset to get final address
			emitAddRAXRCX(textSectionData);
		}

			// Store the computed address to result_var
		emitMovToFrame(X64Register::RAX, result_offset, 64);
		return;
	}

		// Legacy operand-based format
		// All array element address now uses typed payload - no legacy code path
	throw InternalError("ArrayElementAddress without typed payload - should not happen");
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleArrayStore(const IrInstruction& instruction) {
	// Ensure all computed values (especially indices from expressions) are spilled to stack
	// before we load them. This is necessary because variable indices (TempVars) may still
	// be in registers and not yet written to their stack locations.
	flushAllDirtyRegisters();

	// Try typed payload first
	if (instruction.hasTypedPayload()) {
		const ArrayStoreOp& op = std::any_cast<const ArrayStoreOp&>(instruction.getTypedPayload());

		int element_size_bits = op.element_size_in_bits;
		int element_size_bytes = element_size_bits / 8;
		bool base_holds_address = op.base_holds_address;

		// Get the array base address
		StringHandle array_name_handle;
		std::string_view array_name_view;
		int64_t array_base_offset = 0;
		bool array_is_tempvar = false;
		bool array_is_local_id = false;

		if (const auto* string_ptr = std::get_if<StringHandle>(&op.array)) {
			array_name_handle = *string_ptr;
			array_name_view = StringTable::getStringView(array_name_handle);
		} else if (const auto* local_id = std::get_if<LocalVarId>(&op.array)) {
			array_base_offset = getVariableOffsetOrThrow(*local_id, "handleArrayStore local array base");
			array_is_local_id = true;
		} else if (const auto* temp_var = std::get_if<TempVar>(&op.array)) {
			// Array is a TempVar (e.g., from member_access for struct.array_member)
			// The TempVar holds a pointer to the array base
			TempVar array_temp = *temp_var;
			array_base_offset = getStackOffsetFromTempVar(array_temp);
			array_is_tempvar = true;
		}

		// Check if this is a member array access (object.member format)
		bool is_member_array = array_name_view.find('.') != std::string::npos;
		std::string_view object_name;
		std::string_view member_name;
		int64_t member_offset = op.member_offset;  // Get from payload

		if (is_member_array) {
			// Parse object.member
			size_t dot_pos = array_name_view.find('.');
			object_name = array_name_view.substr(0, dot_pos);
			member_name = array_name_view.substr(dot_pos + 1);
		}

		// Get the value to store into RDX or XMM0 (we use RCX for index, RAX for address)
		bool is_float_store = is_floating_point_type(op.elementType());
		bool is_struct_store = is_struct_type(op.elementType());
		std::optional<int64_t> struct_source_offset;
		if (is_struct_store) {
			if (std::holds_alternative<TempVar>(op.value.value)) {
				TempVar value_var = std::get<TempVar>(op.value.value);
				struct_source_offset = getStackOffsetFromTempVar(value_var, op.value.size_in_bits.value);
			} else if (std::holds_alternative<StringHandle>(op.value.value) || std::holds_alternative<LocalVarId>(op.value.value)) {
				const VariableInfo* value_info = findVariableInfo(variableKeyOf(op.value.value).value());
				if (value_info != nullptr) {
					struct_source_offset = value_info->offset;
				}
			}
		}

		auto emitStructCopyToRAX = [&](int64_t source_offset) {
			// Array element stores need to handle small structs whose size is not encodable as a
			// single scalar register move. Copy the source stack object in 8/4/2/1-byte chunks so
			// the same path works for arbitrary small aggregates without relying on helper calls.
			spillAndInvalidateRegisterForManualOverwrite(X64Register::RDX);
			int bytes_copied = 0;
			while (bytes_copied + 8 <= element_size_bytes) {
				emitMovFromFrame(X64Register::RDX, source_offset + bytes_copied);
				emitStoreToMemory(textSectionData, X64Register::RDX, X64Register::RAX, bytes_copied, 8);
				bytes_copied += 8;
			}
			const int chunk_sizes[] = {4, 2, 1};
			const int bit_sizes[] = {32, 16, 8};
			for (size_t chunk_i = 0; chunk_i < sizeof(chunk_sizes) / sizeof(chunk_sizes[0]); ++chunk_i) {
				if (bytes_copied + chunk_sizes[chunk_i] <= element_size_bytes) {
					emitMovFromFrameBySize(X64Register::RDX, source_offset + bytes_copied, bit_sizes[chunk_i]);
					emitStoreToMemory(textSectionData, X64Register::RDX, X64Register::RAX, bytes_copied, chunk_sizes[chunk_i]);
					bytes_copied += chunk_sizes[chunk_i];
				}
			}
		};

		if (std::holds_alternative<unsigned long long>(op.value.value)) {
			// Constant value
			uint64_t value = std::get<unsigned long long>(op.value.value);
			if (is_float_store) {
					// For float constants, we need to load into XMM0
					// First load the bit pattern into RDX, then move to XMM0
				emitMovImm64(X64Register::RDX, value);
					// MOVD XMM0, RDX (0x66 0x48 0x0F 0x6E 0xC2)
				textSectionData.push_back(0x66);
				textSectionData.push_back(0x48);
				textSectionData.push_back(0x0F);
				textSectionData.push_back(0x6E);
				textSectionData.push_back(0xC2);
			} else {
				emitMovImm64(X64Register::RDX, value);
			}
		} else if (!is_struct_store && std::holds_alternative<TempVar>(op.value.value)) {
			// Value from temp var: check if already in register, otherwise load from stack
			TempVar value_var = std::get<TempVar>(op.value.value);
			int64_t value_offset = getStackOffsetFromTempVar(value_var, op.value.size_in_bits.value);

			if (is_float_store) {
				// For floats, check if already in XMM register, otherwise load from stack
				if (auto value_reg = regAlloc.tryGetStackVariableRegister(value_offset); value_reg.has_value()) {
					// Value is already in a register
					// If it's an XMM register and not XMM0, move it
					if (value_reg.value() != X64Register::XMM0) {
						bool is_double = (op.value.size_in_bits == SizeInBits{64});
						emitFloatMovRegToReg(X64Register::XMM0, value_reg.value(), is_double);
					}
				} else {
					// Load float from stack into XMM0
					bool is_double = (op.value.size_in_bits == SizeInBits{64});
					emitFloatMovFromFrame(X64Register::XMM0, value_offset, !is_double);
				}
			} else {
				// Integer/pointer value
				// For pointer array elements, always use element_size_bits (64) not op.value.size_in_bits
				// This ensures pointers are loaded as 64-bit values, not sign-extended 32-bit ints
				int actual_size_bits = element_size_bits;

				// Check if value is already in a register
				if (auto value_reg = regAlloc.tryGetStackVariableRegister(value_offset); value_reg.has_value()) {
					// Value is already in a register - move it to RDX if not already there
					if (value_reg.value() != X64Register::RDX) {
						emitMovRegToReg(value_reg.value(), X64Register::RDX, actual_size_bits);
					}
					// If already in RDX, no move needed
				} else {
					// Not in register - load from stack
					// Use element_size_bits to ensure pointers are loaded correctly as 64-bit
					emitMovFromFrameSized(
						SizedRegister{X64Register::RDX, 64, false},	// dest: 64-bit register
						SizedStackSlot{static_cast<int32_t>(value_offset), actual_size_bits, false}	// source: Never sign-extend pointers!
					);
				}
			}
		} else if (!is_struct_store && (std::holds_alternative<StringHandle>(op.value.value) || std::holds_alternative<LocalVarId>(op.value.value))) {
			// Value from a named variable (e.g., array_store arr, 0, %pa where pa is a pointer variable)
			const VariableInfo* value_info = findVariableInfo(variableKeyOf(op.value.value).value());
			if (value_info != nullptr) {
				int32_t value_offset = value_info->offset;
				if (is_float_store) {
					if (auto value_reg = regAlloc.tryGetStackVariableRegister(value_offset); value_reg.has_value()) {
						if (value_reg.value() != X64Register::XMM0) {
							bool is_double = (op.value.size_in_bits == SizeInBits{64});
							emitFloatMovRegToReg(X64Register::XMM0, value_reg.value(), is_double);
						}
					} else {
						bool is_double = (op.value.size_in_bits == SizeInBits{64});
						emitFloatMovFromFrame(X64Register::XMM0, value_offset, !is_double);
					}
				} else {
					if (auto value_reg = regAlloc.tryGetStackVariableRegister(value_offset); value_reg.has_value()) {
						if (value_reg.value() != X64Register::RDX) {
							emitMovRegToReg(value_reg.value(), X64Register::RDX, element_size_bits);
						}
					} else {
						emitMovFromFrameSized(
							SizedRegister{X64Register::RDX, 64, false},
							SizedStackSlot{value_offset, element_size_bits, false});
					}
				}
			}
		} else if (!is_struct_store) {
			if (const auto* d_val = std::get_if<double>(&op.value.value)) {
			// Floating-point literal stored as double in IrValue.
			// This is the common case for initializers like: double arr[3] = { 1.0, 2.0, 3.0 }.
			// Convert to the target bit-width and load into XMM0 via a GPR.
			uint64_t bits = encodeFloatingImmediateBits(*d_val, element_size_bits);
			emitMovImm64(X64Register::RAX, bits);
			emitMovqGprToXmm(X64Register::RAX, X64Register::XMM0);
			}
		}

		// Get array base offset (only needed if array is StringHandle, not TempVar)
		bool is_global_array = false;
		StringHandle global_array_name;
		if (!array_is_tempvar && !array_is_local_id) {
			StringHandle lookup_name_handle = is_member_array ? StringTable::getOrInternStringHandle(object_name) : array_name_handle;
			// Use find() to avoid creating phantom entries with INT_MIN offset for missing keys
			const auto& scope_vars = variable_scopes.back().variables;
			auto it = scope_vars.find(lookup_name_handle);
			array_base_offset = (it != scope_vars.end()) ? it->second.offset : INT_MIN;
			// Fallback: if not found (offset == INT_MIN), try matching by string to tolerate handle mismatches
			if (array_base_offset == INT_MIN) {
				for (const auto& [handle, info] : scope_vars) {
					if (StringTable::getStringView(handle) == (is_member_array ? object_name : array_name_view)) {
						array_base_offset = info.offset;
						break;
					}
				}
			}
				// If still not found locally, check if it is a global variable
			if (array_base_offset == INT_MIN) {
				StringHandle global_name_handle = is_member_array
					? StringTable::getOrInternStringHandle(object_name)
					: array_name_handle;
				if (isGlobalVariable(global_name_handle)) {
					is_global_array = true;
					global_array_name = global_name_handle;
				}
			}
		}

		FLASH_LOG_FORMAT(Codegen, Debug,
						 "ArrayStore: is_member_array={}, object_name='{}', base_holds_address={}, array_is_tempvar={}, array_base_offset={}, member_offset={}, is_global_array={}",
						 is_member_array, (is_member_array ? object_name : "N/A"), base_holds_address, array_is_tempvar, array_base_offset, member_offset, is_global_array);

		// Shared helper: emit store to [RAX] using is_float_store flag
		auto emitStoreToRAX = [&]() {
			if (is_float_store) {
				bool is_double = (element_size_bits == 64);
				if (is_double) {
					textSectionData.push_back(0xF2);
				} else {
					textSectionData.push_back(0xF3);
				}
				textSectionData.push_back(0x0F);
				textSectionData.push_back(0x11);
				textSectionData.push_back(0x00);
			} else {
				emitStoreToMemory(textSectionData, X64Register::RDX, X64Register::RAX, 0, element_size_bytes);
			}
		};

		// Handle constant vs variable index
		if (std::holds_alternative<unsigned long long>(op.index.value)) {
			// Constant index
			uint64_t index_value = std::get<unsigned long long>(op.index.value);

			if (is_global_array) {
				// Global variable array member: LEA RAX, [RIP + global], then store
				uint32_t reloc_offset = emitLeaRipRelative(X64Register::RAX);
				pending_global_relocations_.push_back({reloc_offset, global_array_name, IMAGE_REL_AMD64_REL32});
				int64_t offset_bytes = member_offset + (index_value * element_size_bytes);
				if (offset_bytes != 0) {
					emitAddImmToReg(textSectionData, X64Register::RAX, offset_bytes);
				}
				if (is_struct_store && struct_source_offset.has_value()) {
					emitStructCopyToRAX(*struct_source_offset);
				} else {
					emitStoreToRAX();
				}
			} else if (base_holds_address) {
				// Base holds an address: load it, then add the member and index
				// offsets. member_offset is 0 for a plain pointer array.
				emitPtrMovFromFrame(X64Register::RAX, array_base_offset);

				int64_t offset_bytes = member_offset + (index_value * element_size_bytes);
				emitAddImmToReg(textSectionData, X64Register::RAX, offset_bytes);

				// Store to [RAX] with appropriate size
				if (is_struct_store && struct_source_offset.has_value()) {
					emitStructCopyToRAX(*struct_source_offset);
				} else {
					emitStoreToRAX();
				}
			} else {
				// Regular array - direct stack access
				int64_t element_offset = array_base_offset + member_offset + (index_value * element_size_bytes);

				if (is_struct_store && struct_source_offset.has_value()) {
					emitLeaFromFrame(X64Register::RAX, static_cast<int32_t>(element_offset));
					emitStructCopyToRAX(*struct_source_offset);
				} else if (is_float_store) {
					// Value is in XMM0 — use float store instruction
					bool is_double = (element_size_bits == 64);
					emitFloatMovToFrame(X64Register::XMM0, static_cast<int32_t>(element_offset), !is_double);
				} else {
					// Store RDX to [RBP + offset] with appropriate size
					emitMovToFrameBySize(X64Register::RDX, static_cast<int32_t>(element_offset), (element_size_bytes) * 8);
				}
			}
		} else if (std::holds_alternative<TempVar>(op.index.value)) {
			// Variable index - compute address at runtime
			TempVar index_var = std::get<TempVar>(op.index.value);
			int64_t index_var_offset = getStackOffsetFromTempVar(index_var, op.index.size_in_bits.value);

			// Load index into RCX (value is already in RDX)
			emitMovFromFrameBySize(X64Register::RCX, static_cast<int32_t>(index_var_offset), op.index.size_in_bits.value);
			emitMultiplyRCXByElementSize(textSectionData, element_size_bytes);

			if (is_global_array) {
				// Global variable array member: LEA RAX, [RIP + global], then add member_offset, then add RCX (runtime index)
				uint32_t reloc_offset = emitLeaRipRelative(X64Register::RAX);
				pending_global_relocations_.push_back({reloc_offset, global_array_name, IMAGE_REL_AMD64_REL32});
				if (member_offset != 0) {
					emitAddImmToReg(textSectionData, X64Register::RAX, member_offset);
				}
				emitAddRAXRCX(textSectionData);
			} else if (base_holds_address) {
				// Base holds an address: load it, add the member offset, then RCX.
				emitPtrMovFromFrame(X64Register::RAX, array_base_offset);
				if (member_offset != 0) {
					emitAddImmToReg(textSectionData, X64Register::RAX, member_offset);
				}
				emitAddRAXRCX(textSectionData);
			} else {
				// LEA RAX, [RBP + array_base_offset]
				int64_t combined_offset = array_base_offset + member_offset;
				emitLeaFromFrame(X64Register::RAX, static_cast<int32_t>(combined_offset));
				// RAX += RCX
				emitAddRAXRCX(textSectionData);
			}

			// Store to [RAX]
			if (is_struct_store && struct_source_offset.has_value()) {
				emitStructCopyToRAX(*struct_source_offset);
			} else {
				emitStoreToRAX();
			}
		} else if (std::holds_alternative<StringHandle>(op.index.value) || std::holds_alternative<LocalVarId>(op.index.value)) {
			// Index is a named variable or local id - get its stack offset
			const VariableInfo* index_info = findVariableInfo(variableKeyOf(op.index.value).value());
			if (index_info == nullptr) {
				throw InternalError("Index variable not found in scope");
				return;
			}
			int64_t index_var_offset = index_info->offset;
			int index_size_in_bits = index_info->size_in_bits.value;

			// Load index into RCX (value is already in RDX)
			emitMovFromFrameBySize(X64Register::RCX, static_cast<int32_t>(index_var_offset), index_size_in_bits);
			emitMultiplyRCXByElementSize(textSectionData, element_size_bytes);

			if (is_global_array) {
				// Global variable array member: LEA RAX, [RIP + global], then add member_offset, then add RCX
				uint32_t reloc_offset = emitLeaRipRelative(X64Register::RAX);
				pending_global_relocations_.push_back({reloc_offset, global_array_name, IMAGE_REL_AMD64_REL32});
				if (member_offset != 0) {
					emitAddImmToReg(textSectionData, X64Register::RAX, member_offset);
				}
				emitAddRAXRCX(textSectionData);
			} else if (base_holds_address) {
				// Base holds an address: load it, add the member offset, then RCX.
				emitPtrMovFromFrame(X64Register::RAX, array_base_offset);
				if (member_offset != 0) {
					emitAddImmToReg(textSectionData, X64Register::RAX, member_offset);
				}
				emitAddRAXRCX(textSectionData);
			} else {
				// LEA RAX, [RBP + array_base_offset]
				int64_t combined_offset = array_base_offset + member_offset;
				emitLeaFromFrame(X64Register::RAX, static_cast<int32_t>(combined_offset));
				// RAX += RCX
				emitAddRAXRCX(textSectionData);
			}

			// Store to [RAX]
			if (is_struct_store && struct_source_offset.has_value()) {
				emitStructCopyToRAX(*struct_source_offset);
			} else {
				emitStoreToRAX();
			}
		} else {
			throw InternalError("ArrayStore index must be constant, TempVar, or StringHandle");
		}
		return;
	}

	// All array store now uses typed payload - no legacy code path
	throw InternalError("ArrayStore without typed payload - should not happen");
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleStringLiteral(const IrInstruction& instruction) {
	const StringLiteralOp& op = instruction.getTypedPayload<StringLiteralOp>();
	TempVar result_var = std::get<TempVar>(op.result);

	// Add string literal to .rdata and get symbol
	std::string_view symbol_name = writer.add_string_literal(op.content);
	int64_t stack_offset = getStackOffsetFromTempVar(result_var);
	temporarySlot(result_var).offset = stack_offset;

	// LEA RAX, [RIP + symbol] with relocation
	uint32_t reloc_offset = emitLeaRipRelative(X64Register::RAX);
	writer.add_relocation(reloc_offset, symbol_name);

	// Store address to stack (64-bit pointer)
	emitMovToFrame(X64Register::RAX, stack_offset, 64);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleMemberAccess(const IrInstruction& instruction) {
	// MemberAccess: %result = member_access [MemberType][MemberSize] %object, member_name, offset

	// Extract typed payload - all MemberAccess instructions use typed payloads
	const MemberLoadOp& op = std::any_cast<const MemberLoadOp&>(instruction.getTypedPayload());

	// Get the object's base stack offset or pointer
	int32_t object_base_offset = 0;
	bool is_pointer_access = false;	// true if object is 'this' or a reference parameter (both are pointers)
	bool is_global_access = false;   // true if object is a global variable
	StringHandle global_object_name;	 // name for global variable access
	[[maybe_unused]] const StackVariableScope& current_scope = variable_scopes.back();

	// Get object base offset
	if (std::holds_alternative<StringHandle>(op.object)) {
		StringHandle object_name_handle = std::get<StringHandle>(op.object);
		auto it = current_scope.variables.find(object_name_handle);
		if (it == current_scope.variables.end()) {
			// Not found in local scope - check if it's a global variable
			bool found_global = false;
			for (const auto& global : global_variables_) {
				if (global.name == object_name_handle) {
					found_global = true;
					is_global_access = true;
					global_object_name = global.name;
					break;
				}
			}
			if (!found_global) {
				FLASH_LOG(Codegen, Error, "MemberAccess missing object: ", StringTable::getStringView(object_name_handle), "\n");
				throw InternalError(std::string("Struct object '") + std::string(StringTable::getStringView(object_name_handle)) + "' not found in scope or globals");
				return;
			}
		} else {
			object_base_offset = it->second.offset;

			// Check if base is a pointer (reference, 'this', or pointer-to-member)
			// Note: 'this' is registered in indirect_stack_info_ via setAddressOnlyInfo
			bool in_indirect_storage = isPointerBaseStorage(object_base_offset);
			FLASH_LOG(Codegen, Debug, "MemberAccess check: object='", StringTable::getStringView(object_name_handle),
					  "' offset=", object_base_offset,
					  " in_indirect_storage=", in_indirect_storage,
					  " is_pointer_to_member=", op.is_pointer_to_member);
			if (in_indirect_storage || op.is_pointer_to_member) {
				is_pointer_access = true;
			}
		}
	} else if (std::holds_alternative<LocalVarId>(op.object)) {
		object_base_offset = getVariableOffsetOrThrow(std::get<LocalVarId>(op.object), "MemberAccess local object");
		if (isPointerBaseStorage(object_base_offset) || op.is_pointer_to_member) {
			is_pointer_access = true;
		}
	} else {
		// Nested case: object is the result of a previous member access
		auto object_temp = std::get<TempVar>(op.object);
		object_base_offset = getStackOffsetFromTempVar(object_temp);

		// Check if this temp var holds a pointer/address (from large member access) or is pointer-to-member
		if (isPointerBaseStorage(object_base_offset, object_temp) || op.is_pointer_to_member) {
			is_pointer_access = true;
		}
	}

	// Calculate the member's actual stack offset
	int32_t member_stack_offset;
	if (is_pointer_access) {
		member_stack_offset = 0;	 // Not used for pointer access
	} else {
		// For a struct at [RBP - 8] with member at offset 4: member is at [RBP - 8 + 4] = [RBP - 4]
		member_stack_offset = object_base_offset + op.offset;
	}

	// Calculate member size in bytes
	int member_size_bytes = op.result.size_in_bits.value / 8;
	// Silently skip access to 0-size struct members (function-only / empty structs).
	// Two known cases:
	//  (a) Type::UserDefined with unresolved metadata — a transitional state for typedefs.
	//  (b) Type::Struct with size 0 — a struct that has only member functions and no data
	//      members (e.g. struct Adder { int sum(int); }). The address is simply the base
	//      pointer (offset 0), so no load instruction is needed.
	bool unresolved_user_defined_member = (member_size_bytes == 0 &&
										   isIrStructType(op.result.effectiveIrType()) &&
										   (op.result.category() != TypeCategory::Struct || !op.result.type_index.is_valid()));

	// Flush all dirty registers to ensure values are saved before allocating
	flushAllDirtyRegisters();

	// Get the result variable's stack offset (needed for both paths)
	auto result_var = std::get<TempVar>(op.result.value);
	int32_t result_offset;
	result_offset = getStackOffsetFromTempVar(result_var);

	// Non-union struct members must preserve their address so nested member access keeps
	// using the subobject as an aggregate base instead of loading raw bytes as though
	// the struct were a scalar value. Large members already require address storage for
	// the same reason. Array members must also keep their address regardless of total
	// size, since subscripting and decay operate on the member's storage location, not
	// on a loaded value. Unions stay load-by-value here so existing scalar-style union
	// member reads and copies keep their current behavior.
	bool keep_member_address = false;
	bool is_addressable_struct_member =
		isIrStructType(op.result.effectiveIrType()) && !op.is_reference() && op.result.type_index.is_valid();
	if (is_addressable_struct_member) {
		if (const TypeInfo* result_type_info = tryGetTypeInfo(op.result.type_index)) {
			if (const StructTypeInfo* result_struct = result_type_info->getStructInfo()) {
				keep_member_address = !result_struct->is_union;
			}
		}
	}
	if (member_size_bytes > 8 || keep_member_address || op.is_array_member) {
		// Allocate a register to compute the address
		X64Register addr_reg = allocateRegisterWithSpilling();

		if (is_global_access) {
			// LEA addr_reg, [RIP + global_name]
			// REX.W + 8D /r for LEA r64, m
			uint8_t rex = 0x48; // REX.W
			if (static_cast<uint8_t>(addr_reg) >= 8) {
				rex |= 0x04; // REX.R
			}
			textSectionData.push_back(rex);
			textSectionData.push_back(0x8D);	 // LEA opcode

			// ModR/M: mod=00 (RIP-relative), reg=addr_reg, r/m=101 (RIP+disp32)
			uint8_t modrm = 0x05 | ((static_cast<uint8_t>(addr_reg) & 0x7) << 3);
			textSectionData.push_back(modrm);

			// Placeholder for relocation (disp32)
			uint32_t reloc_offset = static_cast<uint32_t>(textSectionData.size());
			textSectionData.push_back(0x00);
			textSectionData.push_back(0x00);
			textSectionData.push_back(0x00);
			textSectionData.push_back(0x00);
			pending_global_relocations_.push_back({reloc_offset, global_object_name, IMAGE_REL_AMD64_REL32});

				// If offset != 0, add it to addr_reg
			if (op.offset != 0) {
				emitAddRegImm32(textSectionData, addr_reg, op.offset);
			}
		} else if (is_pointer_access) {
			// Load pointer into addr_reg, then add offset if needed
			emitMovFromFrame(addr_reg, object_base_offset);
			if (op.offset != 0) {
				emitAddRegImm32(textSectionData, addr_reg, op.offset);
			}
		} else {
			// LEA addr_reg, [frame + member_stack_offset]
			int32_t effective_offset = object_base_offset + op.offset;
			emitLeaFromFrame(addr_reg, effective_offset);
		}

		// Store the address to result_offset
		emitMovToFrame(addr_reg, result_offset, 64);
		regAlloc.release(addr_reg);

		// Mark this temp var as containing a pointer/address
		setReferenceInfo(result_offset, TypeIndex{0, op.result.typeEnum()}, op.result.size_in_bits.value, false, result_var);
		return;
	}

	// Allocate a register for loading the member value
	X64Register temp_reg = allocateRegisterWithSpilling();

	if (is_global_access) {
		// LEA temp_reg, [RIP + global] with relocation
		uint32_t reloc_offset = emitLeaRipRelative(temp_reg);
		pending_global_relocations_.push_back({reloc_offset, global_object_name, IMAGE_REL_AMD64_REL32});

		// Load member from [temp_reg + offset]
		bool is_float_type = isIrFloatingPointType(op.result.effectiveIrType());

		if (is_float_type) {
			// For floating-point: load into XMM and store to stack
			X64Register xmm_reg = X64Register::XMM0;
			bool is_float = (op.result.effectiveIrType() == IrType::Float);
			emitFloatLoadFromAddressWithOffset(textSectionData, xmm_reg, temp_reg, op.offset, is_float);

			int32_t float_result_offset = allocateStackSlotForTempVar(result_var.var_number);
			emitFloatMovToFrame(xmm_reg, float_result_offset, is_float);
			regAlloc.release(temp_reg);
			temporarySlot(result_var).offset = float_result_offset;
			return;
		} else {
			// For integers: use standard integer load
			OpCodeWithSize load_opcodes;
			if (member_size_bytes == 8) {
				load_opcodes = generateMovFromMemory(temp_reg, temp_reg, op.offset);
			} else if (member_size_bytes == 4) {
				load_opcodes = generateMovFromMemory32(temp_reg, temp_reg, op.offset);
			} else if (member_size_bytes == 2) {
				load_opcodes = generateMovFromMemory16(temp_reg, temp_reg, op.offset);
			} else if (member_size_bytes == 1) {
				load_opcodes = generateMovFromMemory8(temp_reg, temp_reg, op.offset);
			} else {
				// Unsupported member size (0, 3, 5, 6, 7, etc.) - skip quietly
				if (unresolved_user_defined_member) {
					regAlloc.release(temp_reg);
					return;
				}
				FLASH_LOG_FORMAT(Codegen, Warning,
								 "MemberAccess: Unsupported member size {} bytes for '{}' (type={}, ptr_depth={}, type_index={}), skipping",
								 member_size_bytes, StringTable::getStringView(op.member_name), static_cast<int>(op.result.typeEnum()),
								 op.result.pointer_depth, op.result.type_index);
				regAlloc.release(temp_reg);
				return;
			}
			textSectionData.insert(textSectionData.end(), load_opcodes.op_codes.begin(),
								   load_opcodes.op_codes.begin() + load_opcodes.size_in_bytes);

			// Extract bitfield value if this is a bitfield member
			if (op.bitfield_width.has_value()) {
				emitBitfieldExtract(temp_reg, op.bitfield_bit_offset, *op.bitfield_width, op.result.typeEnum());
			}

			// Store loaded value to result_offset for later use (e.g., indirect_call)
			emitMovToFrame(temp_reg, result_offset, member_size_bytes * 8);
			regAlloc.release(temp_reg);
			temporarySlot(result_var).offset = result_offset;
			return;
		}
	} else if (is_pointer_access) {
		// Load pointer into an allocated register, then load from [ptr_reg + offset]
		FLASH_LOG_FORMAT(Codegen, Debug,
						 "MemberAccess pointer path: object_base_offset={}, op.offset={}, member_size_bytes={}",
						 object_base_offset, op.offset, member_size_bytes);
		X64Register ptr_reg = allocateRegisterWithSpilling();
		emitMovFromFrame(ptr_reg, object_base_offset);

		// Load from [ptr_reg + offset] into temp_reg
		OpCodeWithSize load_opcodes;
		if (member_size_bytes == 8) {
			load_opcodes = generateMovFromMemory(temp_reg, ptr_reg, op.offset);
		} else if (member_size_bytes == 4) {
			load_opcodes = generateMovFromMemory32(temp_reg, ptr_reg, op.offset);
		} else if (member_size_bytes == 2) {
			load_opcodes = generateMovFromMemory16(temp_reg, ptr_reg, op.offset);
		} else if (member_size_bytes == 1) {
			load_opcodes = generateMovFromMemory8(temp_reg, ptr_reg, op.offset);
		} else {
			// Unsupported member size (0, 3, 5, 6, 7, etc.) - skip quietly
			if (unresolved_user_defined_member) {
				regAlloc.release(temp_reg);
				regAlloc.release(ptr_reg);
				return;
			}
			FLASH_LOG_FORMAT(Codegen, Warning,
							 "MemberAccess pointer path: Unsupported member size {} bytes for '{}' (type={}, ptr_depth={}, type_index={}), skipping",
							 member_size_bytes, StringTable::getStringView(op.member_name), static_cast<int>(op.result.typeEnum()),
							 op.result.pointer_depth, op.result.type_index);
			regAlloc.release(temp_reg);
			regAlloc.release(ptr_reg);
			return;
		}
		textSectionData.insert(textSectionData.end(), load_opcodes.op_codes.begin(),
							   load_opcodes.op_codes.begin() + load_opcodes.size_in_bytes);

		// Release pointer register - no longer needed
		regAlloc.release(ptr_reg);

		// Extract bitfield value if this is a bitfield member
		if (op.bitfield_width.has_value()) {
			emitBitfieldExtract(temp_reg, op.bitfield_bit_offset, *op.bitfield_width, op.result.typeEnum());
		}

		// Store loaded value to result_offset for later use (e.g., indirect_call)
		emitMovToFrame(temp_reg, result_offset, member_size_bytes * 8);
		regAlloc.release(temp_reg);
		temporarySlot(result_var).offset = result_offset;
		return;
	} else {
		// For regular struct variables on the stack, load from computed offset
		emitMovFromFrameBySize(temp_reg, member_stack_offset, member_size_bytes * 8);
	}

	// Extract bitfield value if this is a bitfield member
	if (op.bitfield_width.has_value()) {
		emitBitfieldExtract(temp_reg, op.bitfield_bit_offset, *op.bitfield_width, op.result.typeEnum());
	}

	if (op.is_reference()) {
		emitMovToFrame(temp_reg, result_offset, 64);
		regAlloc.release(temp_reg);
		setReferenceInfo(result_offset, TypeIndex{0, op.result.typeEnum()}, op.result.size_in_bits.value, op.is_rvalue_reference(), result_var);
		return;
	}

	// Store the loaded value into the temp slot so subsequent uses read the value,
	// avoiding aliasing the TempVar to the struct member location.
	emitMovToFrame(temp_reg, result_offset, member_size_bytes * 8);
	regAlloc.release(temp_reg);
	temporarySlot(result_var).offset = result_offset;
	return;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleMemberStore(const IrInstruction& instruction) {
	// MemberStore: member_store [MemberType][MemberSize] %object, member_name, offset, %value

	// Extract typed payload - all MemberStore instructions use typed payloads
	const MemberStoreOp& op = std::any_cast<const MemberStoreOp&>(instruction.getTypedPayload());

	// Check if this is a vptr or hidden virtual-base table initialization.
	if (op.vtable_symbol.isValid() || op.virtual_base_table_symbol.isValid()) {
		if (op.virtual_base_table_symbol.isValid()) {
			if (op.virtual_base_table_offsets.empty()) {
				throw InternalError("Virtual-base table initialization has no entries");
			}
			std::vector<char> table_data(op.virtual_base_table_offsets.size() * sizeof(int64_t));
			for (size_t i = 0; i < op.virtual_base_table_offsets.size(); ++i) {
				const int64_t table_offset = op.virtual_base_table_offsets[i];
				std::memcpy(
					table_data.data() + i * sizeof(int64_t),
					&table_offset,
					sizeof(int64_t));
			}
			const auto existing_table = std::find_if(
				global_variables_.begin(),
				global_variables_.end(),
				[&](const GlobalVariableInfo& global) {
					return global.name == op.virtual_base_table_symbol;
				});
			if (existing_table == global_variables_.end()) {
				GlobalVariableInfo table_info;
				table_info.name = op.virtual_base_table_symbol;
				table_info.size_in_bytes = table_data.size();
				table_info.is_initialized = true;
				table_info.init_data = std::move(table_data);
				table_info.is_rodata = true;
				table_info.is_selectany = true;
				global_variables_.push_back(std::move(table_info));
			} else if (existing_table->init_data != table_data) {
				throw InternalError("Virtual-base table symbol was assigned conflicting offsets");
			}
		}

		// This is a runtime dispatch pointer initialization - load its symbol
		// address and store it at the selected subobject offset.
		// Get the object's base stack offset
		int32_t object_base_offset = 0;
		[[maybe_unused]] const StackVariableScope& current_scope = variable_scopes.back();

		if (std::holds_alternative<StringHandle>(op.object) || std::holds_alternative<LocalVarId>(op.object)) {
			const VariableInfo* info = findVariableInfo(variableKeyOf(op.object).value());
			if (info == nullptr) {
				throw InternalError("Struct object not found in scope");
				return;
			}
			object_base_offset = info->offset;
		}

		// Load vtable address using LEA with relocation
		// The vtable symbol (_ZTV...) already points to the function pointer array
		// (the ElfFileWriter's add_vtable creates the symbol at offset +16 past the RTTI header)
		// So we just need a standard PC-relative relocation with the default addend
		uint32_t relocation_offset = emitLeaRipRelative(X64Register::RAX);

		// Add a relocation for the vtable/table symbol
		const StringHandle dispatch_symbol = op.vtable_symbol.isValid()
			? op.vtable_symbol
			: op.virtual_base_table_symbol;
		if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			// Vtables are data objects. Their RIP-relative address materialization
			// uses the direct PC-relative data relocation, not a PLT call relocation.
			writer.add_relocation(
				relocation_offset,
				StringTable::getStringView(dispatch_symbol),
				ELFIO::R_X86_64_PC32);
		} else {
			writer.add_relocation(relocation_offset, StringTable::getStringView(dispatch_symbol));
		}

		// Store vtable pointer to [RCX + op.offset] (this pointer is in RCX)
		// First load 'this' pointer into RCX
		emitMovFromFrame(X64Register::RCX, object_base_offset);

		// Store RAX (vtable address) to [RCX + op.offset]
		emitStoreToMemory(textSectionData, X64Register::RAX, X64Register::RCX, op.offset, 8);

		return;	// Done with vptr initialization
	}

		// Now process the MemberStoreOp
		// Get the value - it could be a TempVar, a literal (unsigned long long, double), or a string_view (variable name)
	bool is_literal = false;
	int64_t literal_value = 0;
	double literal_double_value = 0.0;
	bool is_double_literal = false;
	bool is_variable = false;
	std::optional<VariableKey> variable_key;

	if (std::holds_alternative<TempVar>(op.value.value)) {
			// TempVar - handled below
	} else if (const auto* ull_val = std::get_if<unsigned long long>(&op.value.value)) {
		is_literal = true;
		literal_value = static_cast<int64_t>(*ull_val);
	} else if (const auto* d_val = std::get_if<double>(&op.value.value)) {
		is_literal = true;
		is_double_literal = true;
		literal_double_value = *d_val;
	} else if (std::holds_alternative<StringHandle>(op.value.value) || std::holds_alternative<LocalVarId>(op.value.value)) {
		is_variable = true;
		variable_key = variableKeyOf(op.value.value);
	} else {
		throw InternalError("Value must be TempVar, unsigned long long, double, StringHandle, or LocalVarId");
		return;
	}

		// Get the object's base stack offset or pointer
	int32_t object_base_offset = 0;
	bool is_pointer_access = false;	// true if object is 'this' (a pointer)
	[[maybe_unused]] const StackVariableScope& current_scope = variable_scopes.back();

	if (std::holds_alternative<StringHandle>(op.object)) {
		StringHandle object_name_handle = std::get<StringHandle>(op.object);

			// First check if this is a global variable
		bool is_global_variable = false;
		for (const auto& global : global_variables_) {
			if (global.name == object_name_handle) {
				is_global_variable = true;
				break;
			}
		}

		if (is_global_variable) {
				// Handle global struct member assignment using RIP-relative addressing
				// Load the value into a register first
			X64Register value_reg = allocateRegisterWithSpilling();

			if (is_literal) {
				if (is_double_literal) {
					uint64_t bits = encodeFloatingImmediateBits(literal_double_value, op.value.size_in_bits.value);
					emitMovImm64(value_reg, bits);
				} else {
					uint64_t imm64 = static_cast<uint64_t>(literal_value);
					emitMovImm64(value_reg, imm64);
				}
			} else if (is_variable) {
				const VariableInfo* it = variable_key ? findVariableInfo(*variable_key) : nullptr;
				if (it == nullptr) {
					throw InternalError("Variable not found in scope");
					return;
				}
				int32_t value_offset = it->offset;
				emitMovFromFrameBySize(value_reg, value_offset, op.value.size_in_bits.value);
			} else {
				auto value_var = std::get<TempVar>(op.value.value);
				int32_t value_offset = getStackOffsetFromTempVar(value_var);
				emitMovFromFrameBySize(value_reg, value_offset, op.value.size_in_bits.value);
			}

				// Now store to the global struct member using RIP-relative addressing with offset
				// For doubles: MOVSD [RIP + disp32 + offset], XMM
				// For integers: MOV [RIP + disp32 + offset], reg
			bool is_floating_point = isIrFloatingPointType(op.value.effectiveIrType());
			bool is_float = (op.value.effectiveIrType() == IrType::Float);

			if (is_floating_point) {
					// Move to XMM register for floating-point stores
				X64Register xmm_reg = X64Register::XMM0;
					// MOVQ XMM0, value_reg (reinterpret bits)
				emitMovqGprToXmm(value_reg, xmm_reg);

					// MOVSD/MOVSS [RIP + disp32], XMM0
				textSectionData.push_back(is_float ? 0xF3 : 0xF2);
				textSectionData.push_back(0x0F);
				textSectionData.push_back(0x11);
				uint8_t xmm_bits = static_cast<uint8_t>(xmm_reg) & 0x07;
				textSectionData.push_back(0x05 | (xmm_bits << 3));

					// Placeholder for displacement - will be patched by relocation
				uint32_t reloc_offset = static_cast<uint32_t>(textSectionData.size());
					// The actual displacement should account for the member offset
				int32_t disp_with_offset = op.offset;
				textSectionData.push_back((disp_with_offset >> 0) & 0xFF);
				textSectionData.push_back((disp_with_offset >> 8) & 0xFF);
				textSectionData.push_back((disp_with_offset >> 16) & 0xFF);
				textSectionData.push_back((disp_with_offset >> 24) & 0xFF);

					// Add relocation for the global variable (with offset already included in displacement)
				pending_global_relocations_.push_back({reloc_offset, object_name_handle, IMAGE_REL_AMD64_REL32, op.offset - 4});
			} else {
					// Integer store
				int member_size_bytes = op.value.size_in_bits.value / 8;
				FLASH_LOG_FORMAT(Codegen, Debug, "MemberStore global: size_in_bits={}, member_size_bytes={}", op.value.size_in_bits, member_size_bytes);
				assert(member_size_bytes > 0 && "Global bitfield RMW: op.value.size_in_bits must be storage unit size (>= 8 bits), not bitfield width");
				if (op.bitfield_width.has_value()) {
						// Bitfield global write: read-modify-write via register-based addressing
					size_t width = *op.bitfield_width;
					size_t bit_offset = op.bitfield_bit_offset;
					uint64_t mask = bitfieldMask(width);

						// LEA addr_reg, [RIP + global]
					X64Register addr_reg = allocateRegisterWithSpilling();
					uint32_t reloc_offset_lea = emitLeaRipRelative(addr_reg);
					pending_global_relocations_.push_back({reloc_offset_lea, object_name_handle, IMAGE_REL_AMD64_REL32});

						// Load existing storage unit from [addr_reg + op.offset] into temp_reg
					X64Register temp_reg = allocateRegisterWithSpilling();
					emitMovFromMemory(temp_reg, addr_reg, op.offset, member_size_bytes);

						// Clear the bitfield bits in temp_reg
					emitAndImm64(temp_reg, ~(mask << bit_offset));

						// Shift value into position and mask it
					if (bit_offset > 0) {
						emitShlImm(value_reg, static_cast<uint8_t>(bit_offset));
					}
					emitAndImm64(value_reg, mask << bit_offset);

						// OR value into storage unit
					emitOrReg(temp_reg, value_reg);

						// Store back to [addr_reg + op.offset]
					emitStoreToMemory(textSectionData, temp_reg, addr_reg, op.offset, member_size_bytes);

					regAlloc.release(temp_reg);
					regAlloc.release(addr_reg);
				} else {
						// Non-bitfield integer store: MOV [RIP + disp32], reg
					int size_in_bits = op.value.size_in_bits.value;
					uint8_t src_val = static_cast<uint8_t>(value_reg);
					uint8_t src_bits = src_val & 0x07;
					uint8_t needs_rex_w = (size_in_bits == 64) ? 0x08 : 0x00;
					uint8_t needs_rex_b = (src_val >> 3) & 0x01;
					uint8_t rex = 0x40 | needs_rex_w | needs_rex_b;
					uint8_t emit_rex = (needs_rex_w | needs_rex_b) != 0;

					if (emit_rex) {
						textSectionData.push_back(rex);
					}

					if (size_in_bits == 8) {
						textSectionData.push_back(0x88); // MOV r/m8, r8
					} else {
						textSectionData.push_back(0x89); // MOV r/m32/r/m64, r32/r64
					}

					textSectionData.push_back(0x05 | (src_bits << 3));

						// Placeholder for displacement with member offset
					uint32_t reloc_offset = static_cast<uint32_t>(textSectionData.size());
					int32_t disp_with_offset = op.offset;
					textSectionData.push_back((disp_with_offset >> 0) & 0xFF);
					textSectionData.push_back((disp_with_offset >> 8) & 0xFF);
					textSectionData.push_back((disp_with_offset >> 16) & 0xFF);
					textSectionData.push_back((disp_with_offset >> 24) & 0xFF);

						// Add relocation
					pending_global_relocations_.push_back({reloc_offset, object_name_handle, IMAGE_REL_AMD64_REL32, op.offset - 4});
				}
			}

			regAlloc.release(value_reg);
			return;	// Done with global member store
		}

			// Not a global - look in local scope
		auto it = current_scope.variables.find(object_name_handle);
		if (it == current_scope.variables.end()) {
			throw InternalError("Struct object not found in scope");
			return;
		}
		object_base_offset = it->second.offset;

			// Check if base is a pointer (reference, 'this', or pointer-to-member)
			// Note: 'this' is registered in indirect_stack_info_ via setAddressOnlyInfo
		if (isPointerBaseStorage(object_base_offset) || op.is_pointer_to_member) {
			is_pointer_access = true;
		}
	} else if (std::holds_alternative<LocalVarId>(op.object)) {
		object_base_offset = getVariableOffsetOrThrow(std::get<LocalVarId>(op.object), "MemberStore local object");
		if (isPointerBaseStorage(object_base_offset) || op.is_pointer_to_member) {
			is_pointer_access = true;
		}
	} else {
			// Nested case: object is the result of a previous member access
		auto object_temp = std::get<TempVar>(op.object);
		object_base_offset = getStackOffsetFromTempVar(object_temp);

			// Check if this temp var holds a pointer/address (from large member access) or is pointer-to-member
		if (isPointerBaseStorage(object_base_offset, object_temp) || op.is_pointer_to_member) {
			is_pointer_access = true;
		}
	}

		// Calculate the member's actual stack offset
	int32_t member_stack_offset;
	if (is_pointer_access) {
		member_stack_offset = 0;	 // Not used for pointer access
	} else {
		member_stack_offset = object_base_offset + op.offset;
	}

	// Calculate member size in bytes
	int member_size_bytes = op.value.size_in_bits.value / 8;

	const bool is_non_scalar_struct_value =
		isIrStructType(op.value.effectiveIrType()) &&
		!op.value.pointer_depth.is_pointer() &&
		!op.is_reference() &&
		op.value.size_in_bits > SizeInBits{64};
	if (is_non_scalar_struct_value && is_literal) {
		throw InternalError("Non-scalar aggregate member value must have object storage");
	}
	if (is_non_scalar_struct_value) {
		int32_t source_offset = 0;
		FrameMemoryStorage source_storage = FrameMemoryStorage::Direct;
		if (is_variable) {
			const VariableInfo* source_it = variable_key ? findVariableInfo(*variable_key) : nullptr;
			if (source_it == nullptr) {
				throw InternalError("Aggregate member initializer variable not found in scope");
			}
			source_offset = source_it->offset;
			if (isPointerBaseStorage(source_offset)) {
				source_storage = FrameMemoryStorage::Indirect;
			}
		} else {
			const TempVar source_temp = std::get<TempVar>(op.value.value);
			source_offset = getStackOffsetFromTempVar(source_temp, op.value.size_in_bits.value);
			if (isPointerBaseStorage(source_offset, source_temp)) {
				source_storage = FrameMemoryStorage::Indirect;
			}
		}

		const FrameMemoryLocation source{
			.frame_offset = source_offset,
			.displacement = 0,
			.storage = source_storage};
		const FrameMemoryLocation destination{
			.frame_offset = is_pointer_access ? object_base_offset : member_stack_offset,
			.displacement = is_pointer_access ? op.offset : 0,
			.storage = is_pointer_access ? FrameMemoryStorage::Indirect : FrameMemoryStorage::Direct};
		emitFrameMemoryCopy(source, destination, toBytesExact(op.value.size_in_bits));
		return;
	}

	const bool is_float_pointer_store = is_pointer_access && !op.is_reference() && !op.bitfield_width.has_value() && isIrFloatingPointType(op.value.effectiveIrType());
	if (is_float_pointer_store) {
		const bool is_float = (op.value.effectiveIrType() == IrType::Float);
		X64Register value_xmm = X64Register::Count;
		bool release_value_xmm = false;

		if (is_literal) {
			value_xmm = allocateXMMRegisterWithSpilling();
			release_value_xmm = true;

			X64Register literal_reg = allocateRegisterWithSpilling();
			uint64_t literal_bits = 0;
			if (is_float) {
				float float_value = is_double_literal
										? static_cast<float>(literal_double_value)
										: static_cast<float>(literal_value);
				uint32_t float_bits = 0;
				std::memcpy(&float_bits, &float_value, sizeof(float_bits));
				literal_bits = float_bits;
			} else {
				double double_value = is_double_literal
										  ? literal_double_value
										  : static_cast<double>(literal_value);
				std::memcpy(&literal_bits, &double_value, sizeof(literal_bits));
			}
			emitMovImm64(literal_reg, literal_bits);
			emitMovqGprToXmm(literal_reg, value_xmm);
			regAlloc.release(literal_reg);
		} else {
			int32_t value_offset = 0;
			if (is_variable) {
				const VariableInfo* it = variable_key ? findVariableInfo(*variable_key) : nullptr;
				if (it == nullptr) {
					throw InternalError("Variable not found in scope");
				}
				value_offset = it->offset;
			} else {
				auto value_var = std::get<TempVar>(op.value.value);
				value_offset = getStackOffsetFromTempVar(value_var, op.value.size_in_bits.value);
			}

			if (auto existing_reg = regAlloc.findRegisterForStackOffset(value_offset);
				existing_reg.has_value() && existing_reg.value() >= X64Register::XMM0) {
				value_xmm = existing_reg.value();
			} else {
				value_xmm = allocateXMMRegisterWithSpilling();
				release_value_xmm = true;
				emitFloatMovFromFrame(value_xmm, value_offset, is_float);
			}
		}

		X64Register base_reg = allocateRegisterWithSpilling();
		emitMovFromFrame(base_reg, object_base_offset);
		emitFloatStoreToAddressWithOffset(textSectionData, value_xmm, base_reg, op.offset, is_float);
		regAlloc.release(base_reg);

		if (release_value_xmm) {
			regAlloc.release(value_xmm);
		}
		return;
	}

		// Load the value into a register - allocate through register allocator to avoid conflicts
	X64Register value_reg = allocateRegisterWithSpilling();

	if (op.is_reference()) {
			// value_reg already allocated above
		bool pointer_loaded = false;
		if (is_variable) {
				// Check if this variable is itself a reference (e.g., reference parameter)
			const VariableInfo* it = variable_key ? findVariableInfo(*variable_key) : nullptr;
			if (it != nullptr) {
				int32_t var_offset = it->offset;
					// Check if this stack variable is a reference
				auto ref_info = getIndirectStackInfo(var_offset);
				if (ref_info.has_value()) {
						// This variable is a reference - it already holds a pointer
						// MOV the pointer value, don't take its address
					emitMovFromFrame(value_reg, var_offset);
				} else {
						// This variable is not a reference - take its address
					emitLeaFromFrame(value_reg, var_offset);
				}
				pointer_loaded = true;
			} else if (const auto* global_name = std::get_if<StringHandle>(&op.value.value)) {
				// A namespace-scope/static lvalue binds to its own storage.
				const uint32_t reloc_offset = emitLeaRipRelative(value_reg);
				pending_global_relocations_.push_back({reloc_offset, *global_name, IMAGE_REL_AMD64_REL32});
				pointer_loaded = true;
			}
		} else if (!is_literal) {
				// TempVar - load its value (which is already a pointer from addressof)
			auto value_var = std::get<TempVar>(op.value.value);
			int32_t value_offset = getStackOffsetFromTempVar(value_var);
				// The TempVar contains an address, so we MOV (load value) not LEA (load address of)
			emitMovFromFrame(value_reg, value_offset);
			pointer_loaded = true;
		}
		if (!pointer_loaded) {
			if (is_literal && literal_value == 0) {
				moveImmediateToRegister(value_reg, 0);
				pointer_loaded = true;
			}
		}
		if (!pointer_loaded) {
			FLASH_LOG(Codegen, Error, "Reference member initializer must be an lvalue");
			throw InternalError("Reference member initializer must be an lvalue");
		}
	} else if (is_literal) {
		if (is_double_literal) {
			// Use encodeFloatingImmediateBits so that a double literal stored into a
			// float32 member is first narrowed to float (32-bit IEEE-754 bits) rather
			// than taking the low 32 bits of the 64-bit double representation.
			uint64_t bits = encodeFloatingImmediateBits(literal_double_value, op.value.size_in_bits.value);
			emitMovImm64(value_reg, bits);
		} else {
			uint64_t imm64 = static_cast<uint64_t>(literal_value);
			emitMovImm64(value_reg, imm64);
		}
	} else if (is_variable) {
			// Check if this is a vtable symbol (check vtable_symbol field in MemberStoreOp)
			// This will be handled separately below
		const VariableInfo* it = variable_key ? findVariableInfo(*variable_key) : nullptr;
		if (it == nullptr) {
			throw InternalError("Variable not found in scope");
			return;
		}
		int32_t value_offset = it->offset;
			// If pointer_depth > 0, we need to store the address of the variable (LEA)
			// not the value at that address (MOV). This is used for initializer_list
			// backing arrays where we need to store &array[0], not array[0].
			// A named array used as a scalar/pointer member initializer decays the
			// same way, so its inline storage is addressed rather than loaded.
		const bool source_is_inline_array = it->is_array && !isPointerBaseStorage(value_offset);
		if (op.value.pointer_depth.is_pointer() || source_is_inline_array) {
			emitLeaFromFrame(value_reg, value_offset);
		} else {
			emitMovFromFrameBySize(value_reg, value_offset, op.value.size_in_bits.value);
		}
	} else {
		auto value_var = std::get<TempVar>(op.value.value);
		int32_t value_offset = getStackOffsetFromTempVar(value_var);
			// Only reuse a cached GPR. Floating-point temporaries stay registered in
			// XMM slots, and handing an XMM register to the general-purpose store below
			// would encode it as a wrong GPR. Float values are always mirrored to their
			// frame slot by storeArithmeticResult, so loading from memory is exact.
		auto existing_reg = regAlloc.findRegisterForStackOffset(value_offset);
		if (existing_reg.has_value() && existing_reg.value() < X64Register::XMM0) {
			value_reg = existing_reg.value();
		} else {
			emitMovFromFrameBySize(value_reg, value_offset, op.value.size_in_bits.value);
		}
	}

		// Store the value to the member's location
	if (op.bitfield_width.has_value()) {
			// Bitfield store: read-modify-write to preserve other bitfields in the storage unit
		size_t width = *op.bitfield_width;
		size_t bit_offset = op.bitfield_bit_offset;
		uint64_t mask = bitfieldMask(width);

			// Allocate a temp register for read-modify-write
		X64Register temp_reg = allocateRegisterWithSpilling();

		if (is_pointer_access) {
			X64Register base_reg = allocateRegisterWithSpilling();
			emitMovFromFrame(base_reg, object_base_offset);

				// Load existing storage unit from [base_reg + op.offset] into temp_reg
			emitMovFromMemory(temp_reg, base_reg, op.offset, member_size_bytes);

				// Clear the bitfield bits: AND temp_reg, ~(mask << bit_offset)
			uint64_t clear_mask = ~(mask << bit_offset);
			emitAndImm64(temp_reg, clear_mask);

				// Shift value into position: SHL value_reg, bit_offset
			if (bit_offset > 0) {
				emitShlImm(value_reg, static_cast<uint8_t>(bit_offset));
			}
				// Mask value to width: AND value_reg, (mask << bit_offset)
			emitAndImm64(value_reg, mask << bit_offset);

				// OR value into storage unit: OR temp_reg, value_reg
			emitOrReg(temp_reg, value_reg);

				// Store back to [base_reg + op.offset]
			emitStoreToMemory(textSectionData, temp_reg, base_reg, op.offset, member_size_bytes);

			regAlloc.release(base_reg);
		} else {
				// Load existing storage unit from [RBP + member_stack_offset] into temp_reg
			emitMovFromFrameBySize(temp_reg, member_stack_offset, member_size_bytes * 8);

				// Clear the bitfield bits: AND temp_reg, ~(mask << bit_offset)
			uint64_t clear_mask = ~(mask << bit_offset);
			emitAndImm64(temp_reg, clear_mask);

				// Shift value into position: SHL value_reg, bit_offset
			if (bit_offset > 0) {
				emitShlImm(value_reg, static_cast<uint8_t>(bit_offset));
			}
				// Mask value to width: AND value_reg, (mask << bit_offset)
			emitAndImm64(value_reg, mask << bit_offset);

				// OR value into storage unit: OR temp_reg, value_reg
			emitOrReg(temp_reg, value_reg);

				// Store back to [RBP + member_stack_offset]
			emitStoreToMemory(textSectionData, temp_reg, X64Register::RBP, member_stack_offset, member_size_bytes);
		}

		regAlloc.release(temp_reg);
	} else if (is_pointer_access) {
			// For 'this' pointer or reference: load pointer into base_reg, then store to [base_reg + offset]
			// IMPORTANT: Allocate a register for the base pointer to avoid clobbering value_reg
		X64Register base_reg = allocateRegisterWithSpilling();
		emitMovFromFrame(base_reg, object_base_offset);

			// Store value_reg to [base_reg + op.offset] using helper function
		emitStoreToMemory(textSectionData, value_reg, base_reg, op.offset, member_size_bytes);

			// Release the base register
		regAlloc.release(base_reg);
	} else {
			// For regular struct variables on the stack: store through the absolute-align frame helpers
		emitMovToFrameBySize(value_reg, member_stack_offset, member_size_bytes * 8);
	}

		// Release value_reg - we allocated it above
	regAlloc.release(value_reg);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleAddressOf(const IrInstruction& instruction) {
		// Address-of: &x
		// Check for typed payload
	if (instruction.hasTypedPayload()) {
		const auto& op = instruction.getTypedPayload<AddressOfOp>();

		int32_t var_offset;
		[[maybe_unused]] const StackVariableScope& current_scope = variable_scopes.back();
			// Use register allocator instead of directly using RAX to avoid clobbering dirty registers
		X64Register target_reg = allocateRegisterWithSpilling();
		bool is_global = false;
		StringHandle global_name_handle;

			// Get operand (variable to take address of) from TypedValue
		if (const auto* temp_var = std::get_if<TempVar>(&op.operand.value)) {
				// Taking address of a temporary variable (e.g., for rvalue references)
			TempVar temp = *temp_var;
			var_offset = getStackOffsetFromTempVar(temp);
		} else {
				// Taking address of a named variable
			const VariableKey operand_key = variableKeyOf(op.operand.value).value();
			if (const auto* string = std::get_if<StringHandle>(&operand_key)) {
				global_name_handle = *string;
				// First, check if this is a global/static local variable
				is_global = isGlobalVariable(global_name_handle);
			}

			if (!is_global) {
				const VariableInfo* info = findVariableInfo(operand_key);
				if (info == nullptr) {
						// Special case: This might be taking address of a class member (e.g., &Point::x)
						// which is only valid for pointer-to-member types
						// For now, stub this out - full implementation would need to generate
						// a pointer-to-member constant value
					FLASH_LOG(Codegen, Debug, "AddressOf operand not found in scope - might be pointer-to-member, stubbing with zero");
						// Store zero as a placeholder for pointer-to-member
					emitMovImm64(target_reg, 0);
					return;
				}
				var_offset = info->offset;
			}
		}

			// Calculate the address
		if (is_global) {
				// Global/static local variable - use LEA with RIP-relative addressing
			uint32_t reloc_offset = emitLeaRipRelative(target_reg);
			pending_global_relocations_.push_back({reloc_offset, global_name_handle, IMAGE_REL_AMD64_REL32});
		} else {
				// If the variable is a reference, it already holds an address - use MOV to load it
				// Otherwise, use LEA to compute the address of the variable
			auto ref_info = getIndirectStackInfo(var_offset);
			if (ref_info.has_value()) {
					// Variable is a reference - load the address it contains
				emitMovFromFrame(target_reg, var_offset);
			} else {
					// Regular variable - compute its address
				emitLeaFromFrame(target_reg, var_offset);
			}
		}

			// Store the address to result_var (pointer is always 64-bit)
		int32_t result_offset = getStackOffsetFromTempVar(op.result);
		emitMovToFrameSized(
			SizedRegister{target_reg, 64, false},  // source: 64-bit register
			SizedStackSlot{result_offset, 64, false}	 // dest: 64-bit for pointer
		);

			// NOTE: The result of addressof is a POINTER value, not a reference.
			// However, we mark it in indirect_stack_info_ so that subsequent operations
			// know this TempVar holds a pointer and should be loaded with MOV, not LEA.
			// This is needed for proper handling when passing AddressOf results to functions.
		setAddressOnlyInfo(result_offset, TypeIndex{0, op.operand.typeEnum()}, op.operand.size_in_bits.value, op.result);

			// Release the register since the address has been stored to memory
		regAlloc.release(target_reg);

		return;
	}

		// Legacy format: Operands: [result_var, type, size, operand]
	assert(instruction.getOperandCount() == 4 && "AddressOf must have 4 operands");

	int32_t var_offset = 0;
		// Use register allocator instead of directly using RAX to avoid clobbering dirty registers
	X64Register target_reg = allocateRegisterWithSpilling();
	bool is_global = false;
	StringHandle global_name_handle;

		// Get operand (variable to take address of) - can be string_view, string, or TempVar
	if (instruction.isOperandType<TempVar>(3)) {
			// Taking address of a temporary variable (e.g., for rvalue references)
		TempVar temp = instruction.getOperandAs<TempVar>(3);
		var_offset = getStackOffsetFromTempVar(temp);
	} else {
			// Taking address of a named variable
		assert(instruction.isOperandType<StringHandle>(3) && "AddressOf operand must be string_view, string, or TempVar");
		global_name_handle = instruction.getOperandAs<StringHandle>(3);

			// First, check if this is a global/static local variable
		is_global = isGlobalVariable(global_name_handle);

		if (!is_global) {
			[[maybe_unused]] const StackVariableScope& current_scope = variable_scopes.back();
			auto it = current_scope.variables.find(global_name_handle);
			if (it == current_scope.variables.end()) {
				throw InternalError("Variable not found in scope");
				return;
			}
			var_offset = it->second.offset;
		}
	}

		// Calculate the address
	if (is_global) {
			// Global/static local variable - use LEA with RIP-relative addressing
		uint32_t reloc_offset = emitLeaRipRelative(target_reg);
		pending_global_relocations_.push_back({reloc_offset, global_name_handle, IMAGE_REL_AMD64_REL32});
	} else {
		if (nrvo_local_offsets_.contains(var_offset)) {
			emitMovFromFrame(target_reg, var_offset);
		} else {
				// Regular local variable - LEA RAX, [RBP + offset]
			emitLeaFromFrame(target_reg, var_offset);
		}
	}

		// Store the address to result_var (pointer is always 64-bit)
	auto result_var = instruction.getOperandAs<TempVar>(0);
	int32_t result_offset = getStackOffsetFromTempVar(result_var);
	emitMovToFrameSized(
		SizedRegister{target_reg, 64, false},  // source: 64-bit register
		SizedStackSlot{result_offset, 64, false}	 // dest: 64-bit for pointer
	);

		// Release the register since the address has been stored to memory
	regAlloc.release(target_reg);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleAddressOfMember(const IrInstruction& instruction) {
		// AddressOfMember: &obj.member
		// Calculate address of struct member directly: LEA result, [RBP + obj_offset + member_offset]

	const AddressOfMemberOp& op = std::any_cast<const AddressOfMemberOp&>(instruction.getTypedPayload());

		// Look up the base object's stack offset
	[[maybe_unused]] const StackVariableScope& current_scope = variable_scopes.back();
	auto it = current_scope.variables.find(op.base_object);
	if (it == current_scope.variables.end()) {
		throw InternalError("Base object not found in scope for AddressOfMember");
		return;
	}

	int32_t obj_offset = it->second.offset;

		// Calculate the address:
		// - For regular stack objects, use LEA [RBP + obj_offset + member_offset]
		// - For references and 'this' (registered in indirect_stack_info_), load the base pointer value
		//   from the stack slot, then add the member offset
		// Use register allocator to avoid clobbering dirty registers
	X64Register target_reg = allocateRegisterWithSpilling();
		// Check if base is 'this' by name, OR if base is in indirect_stack_info_
	if (isPointerBaseStorage(obj_offset)) {
		emitMovFromFrame(target_reg, obj_offset);
		if (op.member_offset != 0) {
			emitAddImmToReg(textSectionData, target_reg, op.member_offset);
		}
	} else {
		int32_t combined_offset = obj_offset + op.member_offset;
		emitLeaFromFrame(target_reg, combined_offset);
	}

		// Store the address to result_var (pointer is always 64-bit)
	int32_t result_offset = getStackOffsetFromTempVar(op.result);
	emitMovToFrameSized(
		SizedRegister{target_reg, 64, false},  // source: 64-bit register
		SizedStackSlot{result_offset, 64, false}	 // dest: 64-bit for pointer
	);

		// NOTE: Like AddressOfOp, AddressOfMember produces a plain pointer value.
		// Record that the stack slot already holds an address so later consumers
		// (notably by-address constructor-call lowering) load it with MOV instead
		// of taking the address of the spill slot with LEA.
	setAddressOnlyInfo(result_offset, TypeIndex{0, op.memberType()}, op.member_size_in_bits, op.result);

		// Release the register since the address has been stored to memory
	regAlloc.release(target_reg);

		// DO NOT treat as a true C++ reference - this is a plain pointer value.
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleComputeAddress(const IrInstruction& instruction) {
	// ComputeAddress: One-pass address calculation for complex expressions
	// Handles: &arr[i].member1.member2, &arr[i][j], &arr[i].inner_arr[j].member
	// Algorithm: address = base + (index1 * elem_size1) + (index2 * elem_size2) + ... + member_offset

	flushAllDirtyRegisters();
	const ComputeAddressOp& op = std::any_cast<const ComputeAddressOp&>(instruction.getTypedPayload());

	// Step 1: Load base address into an allocated register. ComputeAddress sits
	// in ordinary expression order, so a live temp may still occupy RAX/RCX.
	X64Register base_reg = allocateRegisterWithSpilling();
	int64_t base_offset = 0;
	bool base_is_global = false;
	StringHandle base_global_name;
	// This describes which object is being addressed, independently of the slot's value type.
	bool base_is_indirect = op.base_storage == ValueStorage::ContainsAddress;
	if (std::holds_alternative<StringHandle>(op.base) || std::holds_alternative<LocalVarId>(op.base)) {
		// Variable name or local id - look up its stack offset
		const VariableKey base_key = variableKeyOf(op.base).value();
		const VariableInfo* info = findVariableInfo(base_key);
		if (info == nullptr) {
			if (const auto* base_name = std::get_if<StringHandle>(&base_key); base_name != nullptr && isGlobalVariable(*base_name)) {
				base_is_global = true;
				base_global_name = *base_name;
			} else {
				throw InternalError("Base variable not found in scope for ComputeAddress");
				return;
			}
		} else {
			base_offset = info->offset;
			// An indirect parameter's home slot contains the address of its object.
			const auto indirect = getIndirectStackInfo(info->offset);
			base_is_indirect = base_is_indirect || nrvo_local_offsets_.contains(base_offset) || (indirect && shouldImplicitlyDeref(*indirect));
		}
	} else {
		// TempVar - get its stack offset
		TempVar base_temp = std::get<TempVar>(op.base);
		base_offset = getStackOffsetFromTempVar(base_temp);
		if (nrvo_local_offsets_.contains(base_offset)) {
			base_is_indirect = true;
		}
	}

	if (base_is_global) {
		uint32_t reloc_offset = emitLeaRipRelative(base_reg);
		pending_global_relocations_.push_back({reloc_offset, base_global_name, IMAGE_REL_AMD64_REL32});
		if (base_is_indirect) {
			emitLoadFromAddressInReg(textSectionData, base_reg, base_reg, sizeof(void*));
		}
	} else if (base_is_indirect) {
		// Base is a reference or pointer - load the address it contains (MOV, not LEA)
		emitMovFromFrame(base_reg, base_offset);
	} else {
		// Base is a regular variable - compute its address (LEA)
		emitLeaFromFrame(base_reg, base_offset);
	}

	// Step 2: Process each array index
	for (const auto& arr_idx : op.array_indices) {
		int element_size_bytes = arr_idx.element_size_bits.value / 8;

		// Load the index into an allocated register
		if (std::holds_alternative<unsigned long long>(arr_idx.index)) {
			// Constant index
			uint64_t index_value = std::get<unsigned long long>(arr_idx.index);
			int64_t offset = index_value * element_size_bytes;

			// Add constant offset to the base register
			if (offset != 0) {
				emitAddImmToReg(textSectionData, base_reg, offset);
			}
		} else if (std::holds_alternative<TempVar>(arr_idx.index)) {
			// Variable index from temp
			TempVar index_var = std::get<TempVar>(arr_idx.index);
			int64_t index_offset = getStackOffsetFromTempVar(index_var);
			X64Register index_reg = allocateRegisterWithSpilling(base_reg);

			// Load index into the allocated register with proper size and sign extension
			bool is_signed = isSignedType(arr_idx.indexType());
			emitMovFromFrameSized(
				SizedRegister{index_reg, 64, false},
				SizedStackSlot{static_cast<int32_t>(index_offset), arr_idx.index_size_bits.value, is_signed});

			// Multiply the index by element size
			emitMultiplyRegByElementSize(textSectionData, index_reg, element_size_bytes);

			// Add the scaled index to the base
			emitAddRegs(textSectionData, base_reg, index_reg);
			regAlloc.release(index_reg);
		} else if (std::holds_alternative<StringHandle>(arr_idx.index) || std::holds_alternative<LocalVarId>(arr_idx.index)) {
			// Variable index from variable name or local id
			const VariableKey index_key = std::holds_alternative<LocalVarId>(arr_idx.index)
				? VariableKey{std::get<LocalVarId>(arr_idx.index)}
				: VariableKey{std::get<StringHandle>(arr_idx.index)};
			const VariableInfo* it = findVariableInfo(index_key);
			if (it == nullptr) {
				throw InternalError("Index variable not found in scope");
				return;
			}
			int64_t index_offset = it->offset;
			SizeInBits index_size_in_bits = getStackVariableLoadSizeBits(index_key);
			X64Register index_reg = allocateRegisterWithSpilling(base_reg);

			// Load index into the allocated register with proper size and sign extension
			bool is_signed = isSignedType(arr_idx.indexType());
			emitMovFromFrameSized(
				SizedRegister{index_reg, 64, false},
				SizedStackSlot{static_cast<int32_t>(index_offset), index_size_in_bits, is_signed});

			// Multiply the index by element size
			emitMultiplyRegByElementSize(textSectionData, index_reg, element_size_bytes);

			// Add the scaled index to the base
			emitAddRegs(textSectionData, base_reg, index_reg);
			regAlloc.release(index_reg);
		}
	}

	// Step 3: Add accumulated member offset (if any)
	if (op.total_member_offset != 0) {
		emitAddImmToReg(textSectionData, base_reg, op.total_member_offset);
	}

	// Step 4: Store result
	int32_t result_offset = getStackOffsetFromTempVar(op.result);
	emitMovToFrameSized(
		SizedRegister{base_reg, 64, false},	// source: 64-bit register
		SizedStackSlot{result_offset, 64, false}	 // dest: 64-bit for pointer
	);
	// ComputeAddress produces a pointer value. Preserve that fact at the backend
	// boundary so call lowering loads the pointer instead of taking its address.
	setAddressOnlyInfo(
		result_offset,
		op.result_type_index,
		op.result_size_bits.value,
		op.result);
	regAlloc.release(base_reg);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleVirtualBaseAdjust(const IrInstruction& instruction) {
	const VirtualBaseAdjustOp& op =
		std::any_cast<const VirtualBaseAdjustOp&>(instruction.getTypedPayload());
	X64Register source_reg = allocateRegisterWithSpilling();

	if (std::holds_alternative<StringHandle>(op.source) || std::holds_alternative<LocalVarId>(op.source)) {
		const VariableInfo* source_it = findVariableInfo(variableKeyOf(op.source).value());
		if (source_it == nullptr) {
			throw InternalError("Virtual-base adjustment source variable is not in the current scope");
		}
		const int32_t source_offset = source_it->offset;
		const bool source_holds_pointer =
			!op.source_is_address || isPointerBaseStorage(source_offset);
		if (source_holds_pointer) {
			emitMovFromFrame(source_reg, source_offset);
		} else {
			emitLeaFromFrame(source_reg, source_offset);
		}
	} else {
		const TempVar source_temp = std::get<TempVar>(op.source);
		const int32_t source_offset = getStackOffsetFromTempVar(source_temp);
		const bool source_holds_pointer =
			!op.source_is_address || isPointerBaseStorage(source_offset, source_temp);
		if (source_holds_pointer) {
			emitMovFromFrame(source_reg, source_offset);
		} else {
			emitLeaFromFrame(source_reg, source_offset);
		}
	}

	emitVirtualBasePointerAdjust(source_reg, op.target_type_index, op.source_type_index, op.virtual_base_index, op.base_resolution);

	const int32_t result_offset = getStackOffsetFromTempVar(op.result);
	emitMovToFrameSized(
		SizedRegister{source_reg, 64, false},
		SizedStackSlot{result_offset, 64, false});
	if (op.source_is_address) {
		const TypeInfo* target_type_info = tryGetTypeInfo(op.target_type_index);
		const StructTypeInfo* target_struct_info =
			target_type_info ? target_type_info->getStructInfo() : nullptr;
		if (!target_struct_info || !target_struct_info->sizeInBits().is_set()) {
			throw InternalError("Virtual-base address adjustment is missing target size metadata");
		}
		setAddressOnlyInfo(
			result_offset,
			op.target_type_index,
			static_cast<int>(target_struct_info->sizeInBits().value),
			op.result);
	}
	regAlloc.release(source_reg);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleDereference(const IrInstruction& instruction) {
		// Dereference: *ptr
		// Check for typed payload
	if (instruction.hasTypedPayload()) {
		const auto& op = instruction.getTypedPayload<DereferenceOp>();

			// THE FIX: Use pointer_depth to determine the correct dereference size
			// If pointer_depth > 1, we're dereferencing a multi-level pointer (e.g., int*** -> int**)
			// and the result is still a pointer (64 bits).
			// If pointer_depth == 1, we're dereferencing to the final value (use pointer.size_in_bits).
		int value_size;
		if (op.pointer.pointer_depth.value > 1) {
			value_size = 64;	 // Result is still a pointer
		} else {
				// Final dereference - use the pointee size (stored in size_in_bits of the pointer's type)
			value_size = op.pointer.size_in_bits.value;
		}

			// Load the pointer into a register
		X64Register ptr_reg;
		[[maybe_unused]] const StackVariableScope& current_scope = variable_scopes.back();

		if (std::holds_alternative<TempVar>(op.pointer.value)) {
			TempVar temp = std::get<TempVar>(op.pointer.value);
			int32_t temp_offset = getStackOffsetFromTempVar(temp);

				// Check if the TempVar is already in a register (e.g., from a previous operation)
			if (auto reg_opt = regAlloc.tryGetStackVariableRegister(temp_offset); reg_opt.has_value()) {
				ptr_reg = reg_opt.value();
			} else {
					// Not in a register, load from stack
				ptr_reg = allocateRegisterWithSpilling();
				emitMovFromFrame(ptr_reg, temp_offset);
			}
		} else {
			const VariableInfo* it = findVariableInfo(variableKeyOf(op.pointer.value).value());
			if (it == nullptr) {
				throw InternalError("Pointer variable not found");
				return;
			}

				// Check if the variable is already in a register
			if (auto reg_opt = regAlloc.tryGetStackVariableRegister(it->offset); reg_opt.has_value()) {
				ptr_reg = reg_opt.value();
			} else {
				ptr_reg = allocateRegisterWithSpilling();
				emitMovFromFrame(ptr_reg, it->offset);
			}
		}

			// Check if we're dereferencing a float/double type - use XMM register and MOVSD/MOVSS
		bool is_float_type = isIrFloatingPointType(op.pointer.effectiveIrType());

		if (is_float_type && op.pointer.pointer_depth.value <= 1) {
				// Only use float instructions for final dereference
				// Use XMM0 as the destination register for float loads
			X64Register xmm_reg = X64Register::XMM0;
			bool is_float = (op.pointer.effectiveIrType() == IrType::Float);

				// Load float/double from memory into XMM register
			emitFloatMovFromMemory(xmm_reg, ptr_reg, 0, is_float);

				// Store the XMM value to the result location
			int32_t result_offset = getStackOffsetFromTempVar(op.result);
			emitFloatMovToFrame(xmm_reg, result_offset, is_float);
			return;
		}

		// Copy whole records by byte count, including sizes such as three bytes.
		if (op.pointer.pointer_depth.value <= 1 && (value_size > 64 || isIrStructType(op.pointer.effectiveIrType()))) {
			int32_t result_offset = getStackOffsetFromTempVar(op.result);
			int struct_size_bytes = (value_size + 7) / 8;

				// Copy from [ptr_reg] to [rbp + result_offset] in 8-byte chunks
			for (int offset = 0; offset < struct_size_bytes;) {
				if (offset + 8 <= struct_size_bytes) {
						// Copy 8 bytes
					X64Register temp_reg = allocateRegisterWithSpilling();
					emitMovFromMemory(temp_reg, ptr_reg, offset, 8);
					emitMovToFrameSized(
						SizedRegister{temp_reg, 64, false},
						SizedStackSlot{result_offset + offset, 64, false});
					regAlloc.release(temp_reg);
					offset += 8;
				} else if (offset + 4 <= struct_size_bytes) {
						// Copy 4 bytes
					X64Register temp_reg = allocateRegisterWithSpilling();
					emitMovFromMemory(temp_reg, ptr_reg, offset, 4);
					emitMovToFrameSized(
						SizedRegister{temp_reg, 32, false},
						SizedStackSlot{result_offset + offset, 32, false});
					regAlloc.release(temp_reg);
					offset += 4;
				} else if (offset + 2 <= struct_size_bytes) {
						// Copy 2 bytes
					X64Register temp_reg = allocateRegisterWithSpilling();
					emitMovFromMemory(temp_reg, ptr_reg, offset, 2);
					emitMovToFrameSized(
						SizedRegister{temp_reg, 16, false},
						SizedStackSlot{result_offset + offset, 16, false});
					regAlloc.release(temp_reg);
					offset += 2;
				} else {
						// Copy 1 byte
					X64Register temp_reg = allocateRegisterWithSpilling();
					emitMovFromMemory(temp_reg, ptr_reg, offset, 1);
					emitMovToFrameSized(
						SizedRegister{temp_reg, 8, false},
						SizedStackSlot{result_offset + offset, 8, false});
					regAlloc.release(temp_reg);
					offset += 1;
				}
			}
			return;
		}

			// Track which register holds the dereferenced value (may differ from ptr_reg for MOVZX)
		X64Register value_reg = ptr_reg;

			// Use emit helper function to generate dereference instruction
			// This handles all sizes (8, 16, 32, 64-bit) and special cases (RBP/R13, RSP/R12)
		if (value_size == 8) {
				// For 8-bit, MOVZX always uses RAX as destination
			value_reg = X64Register::RAX;
		}

		emitMovRegFromMemRegSized(value_reg, ptr_reg, value_size);

			// Store the dereferenced value to result_var
		int32_t result_offset = getStackOffsetFromTempVar(op.result);
		emitMovToFrameBySize(value_reg, result_offset, value_size);

			// CRITICAL FIX: Clear the register association with the old pointer offset
			// After dereferencing, value_reg no longer holds the pointer - it holds the dereferenced value
			// However, we need to be careful: if value_reg was reused from ptr_reg and ptr_reg had
			// an old association with a different offset, we must clear that to prevent corruption.
			// But we don't want to release the register completely, as it might be needed.
			// So we only clear the stack variable offset if it doesn't match the result offset.
		for (auto& reg_info : regAlloc.registers) {
			if (reg_info.reg == value_reg && reg_info.stackVariableOffset != result_offset) {
				reg_info.stackVariableOffset = INT_MIN;
				reg_info.isDirty = false;
			}
		}
		return;
	}

		// Legacy format: Operands: [result_var, type, size, operand]
	assert(instruction.getOperandCount() == 4 && "Dereference must have 4 operands");

	[[maybe_unused]] TypeCategory value_type = instruction.getOperandAs<TypeCategory>(1);
	int value_size = instruction.getOperandAs<int>(2);

		// Load the pointer operand into a register
	X64Register ptr_reg = loadOperandIntoRegister(instruction, 3);

		// Track which register holds the dereferenced value (may differ from ptr_reg for MOVZX)
	X64Register value_reg = ptr_reg;

		// Use emit helper function to generate dereference instruction
		// This handles all sizes (8, 16, 32, 64-bit) and special cases (RBP/R13, RSP/R12)
	if (value_size == 8) {
			// For 8-bit, MOVZX always uses RAX as destination
		value_reg = X64Register::RAX;
	}

	emitMovRegFromMemRegSized(value_reg, ptr_reg, value_size);

		// Store the dereferenced value to result_var
	auto result_var = instruction.getOperandAs<TempVar>(0);
	int32_t result_offset = getStackOffsetFromTempVar(result_var);
	emitMovToFrameBySize(value_reg, result_offset, value_size);

		// CRITICAL FIX: Clear the register association with the old pointer offset
		// After dereferencing, value_reg no longer holds the pointer - it holds the dereferenced value
		// However, we need to be careful: if value_reg was reused from ptr_reg and ptr_reg had
		// an old association with a different offset, we must clear that to prevent corruption.
		// But we don't want to release the register completely, as it might be needed.
		// So we only clear the stack variable offset if it doesn't match the result offset.
	for (auto& reg_info : regAlloc.registers) {
		if (reg_info.reg == value_reg && reg_info.stackVariableOffset != result_offset) {
			reg_info.stackVariableOffset = INT_MIN;
			reg_info.isDirty = false;
		}
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleDereferenceStore(const IrInstruction& instruction) {
		// DereferenceStore: *ptr = value
		// Store a value through a pointer
	assert(instruction.hasTypedPayload() && "DereferenceStore instruction must use typed payload");
	const auto& op = instruction.getTypedPayload<DereferenceStoreOp>();

		// Flush all dirty registers before loading values from stack
		// This ensures that any values computed in previous instructions (like ADD)
		// are written to their stack locations before we try to load them
	flushAllDirtyRegisters();

	int value_size = op.value.size_in_bits.value;
	int value_size_bytes = (value_size + 7) / 8;

		// Resolve the frame slot that holds the destination address
	int32_t pointer_slot_offset = -1;
	if (const auto* temp_var = std::get_if<TempVar>(&op.pointer.value)) {
		pointer_slot_offset = getStackOffsetFromTempVar(*temp_var);
	} else {
		const VariableInfo* it = findVariableInfo(variableKeyOf(op.pointer.value).value());
		if (it == nullptr) {
			throw InternalError("Pointer variable not found in DereferenceStore");
			return;
		}
		pointer_slot_offset = it->offset;
	}
	if (pointer_slot_offset == -1) {
		throw InternalError("Pointer slot has no stack offset in DereferenceStore");
	}

		// Aggregate values larger than one register cannot move through a single
		// load/store pair. Copy every byte between the source slot and the memory
		// addressed by the pointer slot instead, so struct stores through
		// references keep all members.
	if (value_size_bytes > 8) {
		std::optional<int32_t> value_slot_offset;
		if (const auto* temp_var = std::get_if<TempVar>(&op.value.value)) {
			int32_t temp_offset = getStackOffsetFromTempVar(*temp_var);
			if (temp_offset != -1) {
				value_slot_offset = temp_offset;
			}
		} else if (std::holds_alternative<StringHandle>(op.value.value) || std::holds_alternative<LocalVarId>(op.value.value)) {
			const VariableInfo* it = findVariableInfo(variableKeyOf(op.value.value).value());
			if (it != nullptr) {
				value_slot_offset = it->offset;
			}
		}
		if (!value_slot_offset.has_value()) {
			throw InternalError("Aggregate DereferenceStore requires a memory-resident value");
		}
		emitFrameMemoryCopy(
			FrameMemoryLocation{*value_slot_offset, 0, FrameMemoryStorage::Direct},
			FrameMemoryLocation{pointer_slot_offset, 0, FrameMemoryStorage::Indirect},
			SizeInBytes{value_size_bytes});
		return;
	}

		// Allocate registers through the register allocator to avoid conflicts
	X64Register ptr_reg = allocateRegisterWithSpilling();
	[[maybe_unused]] const StackVariableScope& current_scope = variable_scopes.back();

	emitMovFromFrame(ptr_reg, pointer_slot_offset);

		// Allocate a second register for the value - must be different from ptr_reg
	X64Register value_reg = allocateRegisterWithSpilling(ptr_reg);

	if (const auto* ull_val = std::get_if<unsigned long long>(&op.value.value)) {
		uint64_t imm_value = *ull_val;
		emitMovImm64(value_reg, imm_value);
	} else if (const auto* d_val = std::get_if<double>(&op.value.value)) {
		double double_value = *d_val;
		uint64_t bits = encodeFloatingImmediateBits(double_value, value_size);
		emitMovImm64(value_reg, bits);
	} else if (std::holds_alternative<TempVar>(op.value.value)) {
		TempVar value_temp = std::get<TempVar>(op.value.value);
		int32_t value_offset = getStackOffsetFromTempVar(value_temp);
		emitMovFromFrameSized(
			SizedRegister{value_reg, static_cast<uint8_t>(value_size), isSignedType(op.value.typeEnum())},
			SizedStackSlot{value_offset, value_size, isSignedType(op.value.typeEnum())});
	} else if (std::holds_alternative<StringHandle>(op.value.value) || std::holds_alternative<LocalVarId>(op.value.value)) {
		const VariableInfo* it = findVariableInfo(variableKeyOf(op.value.value).value());
		if (it != nullptr) {
			emitMovFromFrameSized(
				SizedRegister{value_reg, static_cast<uint8_t>(value_size), isSignedType(op.value.typeEnum())},
				SizedStackSlot{static_cast<int32_t>(it->offset), value_size, isSignedType(op.value.typeEnum())});
		}
	}

		// Store value_reg to [ptr_reg] with appropriate size
	emitStoreToMemory(textSectionData, value_reg, ptr_reg, 0, value_size_bytes);

	regAlloc.release(ptr_reg);
	regAlloc.release(value_reg);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleConditionalBranch(const IrInstruction& instruction) {
		// Conditional branch: test condition, jump if false to else_label, fall through to then_label
	assert(instruction.hasTypedPayload() && "ConditionalBranch instruction must use typed payload");
	const auto& cond_branch_op = instruction.getTypedPayload<CondBranchOp>();
	IrValue condition_value = cond_branch_op.condition.value;
	auto then_label = cond_branch_op.getLabelTrue();
	auto else_label = cond_branch_op.getLabelFalse();
		// Flush all dirty registers before branching
	flushAllDirtyRegisters();

		// Load condition value into a register
	X64Register condition_reg = X64Register::RAX;

	if (std::holds_alternative<TempVar>(condition_value)) {
		auto temp_var = std::get<TempVar>(condition_value);
		int var_offset = getStackOffsetFromTempVar(temp_var);

			// Look up the actual size of this temp var (default to 32 if not found)
		int load_size = 32;
		const int size_bits = temporarySlot(temp_var).size_bits;
		if (size_bits > 0) {
			load_size = size_bits;
		}

			// For narrow conditions (bool8/16/32), always reload into RAX using size-aware MOV
			// to canonicalize upper bits before TEST.
		if (load_size < 64) {
			emitMovFromFrameBySize(X64Register::RAX, var_offset, load_size);
			condition_reg = X64Register::RAX;
		} else {
				// Check if temp var is already in a register
			if (auto reg = regAlloc.tryGetStackVariableRegister(var_offset); reg.has_value()) {
				condition_reg = reg.value();
			} else {
					// Load from memory with correct size
				emitMovFromFrameBySize(X64Register::RAX, var_offset, load_size);
				condition_reg = X64Register::RAX;
			}
		}
	} else if (std::holds_alternative<StringHandle>(condition_value) || std::holds_alternative<LocalVarId>(condition_value)) {
		const VariableInfo* var_info = findVariableInfo(variableKeyOf(condition_value).value());

		if (var_info) {
				// Use the size stored in the variable info, default to 32 if 0 (shouldn't happen)
			int load_size = var_info->size_in_bits.is_set() ? var_info->size_in_bits.value : 32;

				// For narrow conditions (bool8/16/32), always reload into RAX using size-aware MOV
				// to canonicalize upper bits before TEST.
			if (load_size < 64) {
				emitMovFromFrameBySize(X64Register::RAX, var_info->offset, load_size);
				condition_reg = X64Register::RAX;
			} else {
					// Check if variable is already in a register
				if (auto reg = regAlloc.tryGetStackVariableRegister(var_info->offset); reg.has_value()) {
					condition_reg = reg.value();
				} else {
					emitMovFromFrameBySize(X64Register::RAX, var_info->offset, load_size);
					condition_reg = X64Register::RAX;
				}
			}
		}
	} else if (const auto* ull_val = std::get_if<unsigned long long>(&condition_value)) {
			// Immediate value
		unsigned long long value = *ull_val;

			// MOV RAX, imm64
		emitMovImm64(X64Register::RAX, value);
		condition_reg = X64Register::RAX;
	}

		// Test if condition is non-zero: TEST reg, reg
	emitTestRegReg(condition_reg);

		// Check if then_label is a backward reference (already defined)
		// This happens in do-while loops where we jump back to the start when true
	bool then_is_backward = label_positions_.find(then_label) != label_positions_.end();

	if (then_is_backward) {
			// For do-while: then_label is backward (jump to loop start), else_label is forward (fall through to end)
			// Use JNZ (jump if not zero) to then_label, fall through to else_label
		textSectionData.push_back(0x0F); // Two-byte opcode prefix
		textSectionData.push_back(0x85); // JNZ/JNE rel32

		uint32_t then_patch_position = static_cast<uint32_t>(textSectionData.size());
		textSectionData.push_back(0x00);
		textSectionData.push_back(0x00);
		textSectionData.push_back(0x00);
		textSectionData.push_back(0x00);

		pending_branches_.push_back({then_label, then_patch_position});
			// Fall through to else block (loop end)
	} else {
			// For while/if: then_label is forward (fall through to body), else_label is forward (jump to end)
			// Use JZ (jump if zero) to else_label, fall through to then_label
		textSectionData.push_back(0x0F); // Two-byte opcode prefix
		textSectionData.push_back(0x84); // JZ/JE rel32

		uint32_t else_patch_position = static_cast<uint32_t>(textSectionData.size());
		textSectionData.push_back(0x00);
		textSectionData.push_back(0x00);
		textSectionData.push_back(0x00);
		textSectionData.push_back(0x00);

		pending_branches_.push_back({else_label, else_patch_position});
			// Fall through to then block
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleFunctionAddress(const IrInstruction& instruction) {
		// Extract typed payload - all FunctionAddress instructions use typed payloads
	const FunctionAddressOp& op = std::any_cast<const FunctionAddressOp&>(instruction.getTypedPayload());

	flushAllDirtyRegisters();

	auto result_var = std::get<TempVar>(op.result.value);

		// Get result offset
	int result_offset = getStackOffsetFromTempVar(result_var);

		// Load the address of the function into RAX using RIP-relative addressing
		// LEA RAX, [RIP + function_name]  (position-independent code, uses REL32 relocation)
	textSectionData.push_back(0x48); // REX.W
	textSectionData.push_back(0x8D); // LEA
	textSectionData.push_back(0x05); // ModR/M: RAX, [RIP + disp32]

		// Add placeholder for the displacement (will be filled by relocation)
	uint32_t reloc_position = static_cast<uint32_t>(textSectionData.size());
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);

		// Add REL32 relocation for the function address (RIP-relative)
		// All FunctionAddress instructions should now have the mangled name pre-computed
		// Phase 4: Use helper
	std::string_view mangled = StringTable::getStringView(op.getMangledName());
	assert(!mangled.empty() && "FunctionAddress instruction missing mangled_name");
	writer.add_relocation(reloc_position, mangled, IMAGE_REL_AMD64_REL32);

		// Store RAX to result variable
	emitMovToFrame(X64Register::RAX, result_offset, 64);

	regAlloc.reset();
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleIndirectCall(const IrInstruction& instruction) {
		// IndirectCall: Call through function pointer
	auto& op = instruction.getTypedPayload<IndirectCallOp>();

	flushAllDirtyRegisters();

	int return_size_bits = op.return_size_in_bits.value;
	const bool returns_valueless_void =
		op.returnType() == TypeCategory::Void && !op.returns_reference && !op.return_pointer_depth.is_pointer();
	if (!returns_valueless_void && return_size_bits <= 0) {
		throw InternalError("IndirectCallOp is missing its return storage size");
	}

		// Get result offset
	int result_offset = 0;
	if (!returns_valueless_void) {
		if (op.result_to_hidden_return_slot) {
			// The callee constructs directly in our own hidden return slot.
		} else {
			result_offset = op.result_destination.has_value()
				? getVariableOffsetOrThrow(*op.result_destination, "indirect call result destination")
				: getStackOffsetFromTempVar(op.result);
		}
	}

	constexpr bool is_coff_format = !std::is_same_v<TWriterClass, ElfFileWriter>;
	const size_t max_int_regs = is_coff_format ? 4 : 6;
	const size_t max_float_regs = is_coff_format ? 4 : 8;
	const size_t shadow_space = is_coff_format ? 32 : 0;
	const auto win64_copies = emitWin64SmallIndirectArgumentCopies(op.arguments, op.usesReturnSlot() ? 1 : 0);

		// First pass: spill overflow arguments into the caller's outgoing area.
	size_t int_reg_index = op.usesReturnSlot() ? 1 : 0;
	size_t float_reg_index = 0;
	size_t win_position_idx = op.usesReturnSlot() ? 1 : 0;
	size_t stack_arg_count = 0;
	auto advanceStackArgCount = [&](size_t slots) {
		stack_arg_count += slots;
	};
	for (size_t i = 0; i < op.arguments.size(); ++i) {
		const auto& arg = op.arguments[i];
		const bool is_reference_arg = arg.is_reference();
		const bool is_float_arg = isIrFloatingPointType(arg.effectiveIrType()) &&
			!arg.pointer_depth.is_pointer() && !is_reference_arg;
		const bool promote_vararg_float = op.is_variadic &&
										 i >= op.fixed_argument_count &&
										 arg.effectiveIrType() == IrType::Float;
		const std::optional<SysVAbiValueLayout> sysv_aggregate = classifySysVAggregate(arg);

		bool goes_on_stack = false;
		int stack_offset = 0;
		if (is_coff_format) {
			size_t position = win_position_idx++;
			goes_on_stack = position >= WIN64_INT_PARAM_REGS.size();
			if (goes_on_stack) {
				stack_offset = static_cast<int>(getWin64CallerOverflowOffset(position));
			}
		} else if (sysv_aggregate.has_value()) {
			goes_on_stack = sysv_aggregate->isMemory() ||
				int_reg_index + sysv_aggregate->integerRegisterCount() > max_int_regs ||
				float_reg_index + sysv_aggregate->sseRegisterCount() > max_float_regs;
			if (!goes_on_stack) {
				int_reg_index += sysv_aggregate->integerRegisterCount();
				float_reg_index += sysv_aggregate->sseRegisterCount();
			}
			if (goes_on_stack) {
				stack_offset = static_cast<int>(shadow_space + stack_arg_count * 8);
			}
		} else if (is_float_arg) {
			goes_on_stack = float_reg_index >= max_float_regs;
			float_reg_index++;
			if (goes_on_stack) {
				stack_offset = static_cast<int>(shadow_space + stack_arg_count * 8);
			}
		} else {
			goes_on_stack = int_reg_index + 1 > max_int_regs;
			int_reg_index++;
			if (goes_on_stack) {
				stack_offset = static_cast<int>(shadow_space + stack_arg_count * 8);
			}
		}

		if (!goes_on_stack) {
			continue;
		}
		if (emitWin64ArgumentCopyToStack(win64_copies, i, stack_offset)) {
			advanceStackArgCount(1);
			continue;
		}

		if (is_float_arg) {
			X64Register temp_xmm = allocateXMMRegisterWithSpilling();
			if (std::holds_alternative<double>(arg.value)) {
				double float_value = std::get<double>(arg.value);
				uint64_t bits;
				if (arg.effectiveIrType() == IrType::Float && !promote_vararg_float) {
					float float_val = static_cast<float>(float_value);
					uint32_t float_bits;
					std::memcpy(&float_bits, &float_val, sizeof(float_bits));
					bits = float_bits;
				} else {
					std::memcpy(&bits, &float_value, sizeof(bits));
				}
				X64Register temp_gpr = allocateRegisterWithSpilling();
				emitMovImm64(temp_gpr, bits);
				emitMovqGprToXmm(temp_gpr, temp_xmm);
				if (op.is_variadic && is_coff_format) {
					emitStoreToRSP(textSectionData, temp_gpr, stack_offset);
					regAlloc.release(temp_gpr);
					regAlloc.release(temp_xmm);
					advanceStackArgCount(1);
					continue;
				}
				regAlloc.release(temp_gpr);
			} else if (const auto* temp_var = std::get_if<TempVar>(&arg.value)) {
				int arg_offset = getStackOffsetFromTempVar(*temp_var, arg.size_in_bits.value);
				bool is_float = (arg.effectiveIrType() == IrType::Float);
				emitFloatMovFromFrame(temp_xmm, arg_offset, is_float);
				if (promote_vararg_float) {
					emitCvtss2sd(temp_xmm, temp_xmm);
				}
			} else if (const std::optional<VariableKey> arg_key = variableKeyOf(arg.value); arg_key.has_value()) {
				int arg_offset = getVariableOffsetOrThrow(*arg_key, "handleIndirectCall stack float arg");
				bool is_float = (arg.effectiveIrType() == IrType::Float);
				emitFloatMovFromFrame(temp_xmm, arg_offset, is_float);
				if (promote_vararg_float) {
					emitCvtss2sd(temp_xmm, temp_xmm);
				}
			}
			emitFloatStoreToRSP(textSectionData, temp_xmm, stack_offset, !promote_vararg_float && arg.effectiveIrType() == IrType::Float);
			regAlloc.release(temp_xmm);
			advanceStackArgCount(1);
		} else if (is_reference_arg || shouldPassStructByAddress(arg)) {
			X64Register temp_reg = allocateRegisterWithSpilling();
			if (!emitLoadAddressLikeArgument(temp_reg, arg)) {
				throw InternalError("Stack indirect-call argument marked pass-by-address is not addressable");
			}
			emitStoreToRSP(textSectionData, temp_reg, stack_offset);
			regAlloc.release(temp_reg);
			advanceStackArgCount(1);
		} else if (sysv_aggregate.has_value()) {
			emitAggregateToStack(arg, stack_offset);
			advanceStackArgCount(static_cast<size_t>((arg.size_in_bits.value + 63) / 64));
		} else {
			X64Register temp_reg = loadTypedValueIntoRegister(arg);
			emitStoreToRSP(textSectionData, temp_reg, stack_offset);
			regAlloc.release(temp_reg);
			advanceStackArgCount(1);
		}
	}

		// Second pass: load arguments that fit in registers.
	int_reg_index = op.usesReturnSlot() ? 1 : 0;
	float_reg_index = 0;
	win_position_idx = op.usesReturnSlot() ? 1 : 0;
	for (size_t i = 0; i < op.arguments.size(); ++i) {
		const auto& arg = op.arguments[i];
		const TypeCategory arg_type = arg.typeEnum();
		const bool is_reference_arg = arg.is_reference();
		const bool is_float_arg = isIrFloatingPointType(arg.effectiveIrType()) &&
			!arg.pointer_depth.is_pointer() && !is_reference_arg;
		const bool promote_vararg_float = op.is_variadic &&
										 i >= op.fixed_argument_count &&
										 arg.effectiveIrType() == IrType::Float;
		const std::optional<SysVAbiValueLayout> sysv_aggregate = classifySysVAggregate(arg);

		bool use_register = false;
		X64Register target_reg = X64Register::RAX;
		if (is_coff_format) {
			size_t position = win_position_idx++;
			use_register = position < WIN64_INT_PARAM_REGS.size();
			if (use_register) {
				const Win64ScalarArgumentClass argument_class =
					is_float_arg ? Win64ScalarArgumentClass::FloatingPoint
								 : Win64ScalarArgumentClass::Integer;
				target_reg = getWin64ScalarArgumentRegister(position, argument_class);
			}
		} else if (sysv_aggregate.has_value()) {
			use_register = !sysv_aggregate->isMemory() &&
				int_reg_index + sysv_aggregate->integerRegisterCount() <= max_int_regs &&
				float_reg_index + sysv_aggregate->sseRegisterCount() <= max_float_regs;
		} else if (is_float_arg) {
			if (float_reg_index < max_float_regs) {
				use_register = true;
				target_reg = getFloatParamReg<TWriterClass>(float_reg_index++);
			}
		} else {
			if (int_reg_index + 1 <= max_int_regs) {
				use_register = true;
				target_reg = getIntParamReg<TWriterClass>(int_reg_index);
				int_reg_index++;
			}
		}

		if (!use_register) {
			if (!is_coff_format) {
				if (sysv_aggregate.has_value()) {
					// Failed aggregate allocation consumes neither register bank.
				} else if (is_float_arg) {
					float_reg_index++;
				} else {
					int_reg_index++;
				}
			}
			continue;
		}

		if (sysv_aggregate.has_value()) {
			emitSysVAggregateToRegisters(arg, *sysv_aggregate, int_reg_index, float_reg_index);
			continue;
		}

		if (emitWin64ArgumentCopyAddress(target_reg, win64_copies, i)) {
			continue;
		}
		if ((is_reference_arg || shouldPassStructByAddress(arg)) &&
			(std::holds_alternative<StringHandle>(arg.value) ||
			 std::holds_alternative<LocalVarId>(arg.value) ||
			 std::holds_alternative<TempVar>(arg.value))) {
			if (!emitLoadAddressLikeArgument(target_reg, arg)) {
				throw InternalError("Register indirect-call argument marked pass-by-address is not addressable");
			}
			continue;
		}

		if (is_float_arg && std::holds_alternative<double>(arg.value)) {
			double float_value = std::get<double>(arg.value);
			uint64_t bits;
			if (arg.effectiveIrType() == IrType::Float && !promote_vararg_float) {
				float float_val = static_cast<float>(float_value);
				uint32_t float_bits;
				std::memcpy(&float_bits, &float_val, sizeof(float_bits));
				bits = float_bits;
			} else {
				std::memcpy(&bits, &float_value, sizeof(bits));
			}
			X64Register temp_gpr = allocateRegisterWithSpilling();
			emitMovImm64(temp_gpr, bits);
			emitMovqGprToXmm(temp_gpr, target_reg);
			if (op.is_variadic && is_coff_format) {
				emitMovqXmmToGpr(target_reg, getIntParamReg<TWriterClass>(win_position_idx - 1));
			}
			regAlloc.release(temp_gpr);
			continue;
		}

		if (std::holds_alternative<unsigned long long>(arg.value)) {
			unsigned long long value = std::get<unsigned long long>(arg.value);
			if (!is_float_arg && arg.size_in_bits == SizeInBits{32}) {
				emitMovImm32(target_reg, static_cast<uint32_t>(value));
			} else if (!is_float_arg) {
				emitMovImm64(target_reg, value);
			}
		} else if (std::holds_alternative<TempVar>(arg.value)) {
			const TempVar temp_var = std::get<TempVar>(arg.value);
			int arg_offset = getStackOffsetFromTempVar(temp_var, arg.size_in_bits.value);
			if (is_float_arg) {
				bool is_float = (arg.effectiveIrType() == IrType::Float);
				emitFloatMovFromFrame(target_reg, arg_offset, is_float);
				if (promote_vararg_float) {
					emitCvtss2sd(target_reg, target_reg);
				}
				if (op.is_variadic && is_coff_format) {
					emitMovqXmmToGpr(target_reg, getIntParamReg<TWriterClass>(win_position_idx - 1));
				}
			} else {
				emitMovFromFrameSized(
					SizedRegister{target_reg, 64, false},
					SizedStackSlot{arg_offset, arg.size_in_bits.value, isSignedType(arg_type)});
			}
		} else if (const std::optional<VariableKey> arg_key = variableKeyOf(arg.value); arg_key.has_value()) {
			if (findVariableInfo(*arg_key) == nullptr && emitGlobalScalarLoad(target_reg, arg)) {
				continue;
			}
			int arg_offset = getVariableOffsetOrThrow(*arg_key, "handleIndirectCall register arg");
			if (is_float_arg) {
				bool is_float = (arg.effectiveIrType() == IrType::Float);
				emitFloatMovFromFrame(target_reg, arg_offset, is_float);
				if (promote_vararg_float) {
					emitCvtss2sd(target_reg, target_reg);
				}
				if (op.is_variadic && is_coff_format) {
					emitMovqXmmToGpr(target_reg, getIntParamReg<TWriterClass>(win_position_idx - 1));
				}
			} else {
				emitMovFromFrameSized(
					SizedRegister{target_reg, 64, false},
					SizedStackSlot{arg_offset, arg.size_in_bits.value, isSignedType(arg_type)});
			}
		}
	}

	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
		if (op.is_variadic) {
			const size_t xmm_count = std::min(float_reg_index, max_float_regs);
			textSectionData.push_back(0xB0);
			textSectionData.push_back(static_cast<uint8_t>(xmm_count));
		}
	}

		// Load the hidden return slot after argument setup so temporary register traffic in
		// the spill/register passes cannot overwrite the ABI-mandated first parameter.
	if (op.usesReturnSlot()) {
		X64Register return_slot_reg = getIntParamReg<TWriterClass>(0);
		if (op.result_to_hidden_return_slot) {
			auto return_slot_it = variable_scopes.back().variables.find(StringTable::getOrInternStringHandle("__return_slot"));
			if (return_slot_it == variable_scopes.back().variables.end()) {
				throw InternalError("Indirect call forwarding into a hidden return slot has no hidden return slot");
			}
			emitMovFromFrame(return_slot_reg, return_slot_it->second.offset);
		} else {
			emitLeaFromFrame(return_slot_reg, result_offset);
		}
	}

		// Load the call target after argument setup so temporary register traffic in the
		// spill/register passes cannot overwrite the function pointer in RAX. RAX is safe
		// here because neither Win64 nor SysV uses it as an incoming argument register.
	X64Register func_ptr_reg = X64Register::RAX;
	if (const auto* temp_var_ptr = std::get_if<TempVar>(&op.function_pointer)) {
		int func_ptr_offset = getStackOffsetFromTempVar(*temp_var_ptr);
		emitMovFromFrame(func_ptr_reg, func_ptr_offset);
	} else {
		const VariableKey ptr_key = variableKeyOf(op.function_pointer).value();
		bool is_global = false;
		if (const auto* var_name_handle = std::get_if<StringHandle>(&ptr_key)) {
			for (const auto& global : global_variables_) {
				if (global.name == *var_name_handle) {
					is_global = true;
					break;
				}
			}
		}
		if (is_global) {
			StringHandle global_name = std::get<StringHandle>(ptr_key);
			uint32_t reloc_offset = emitMovRipRelative(X64Register::RAX, 64);
			pending_global_relocations_.push_back({reloc_offset, global_name, IMAGE_REL_AMD64_REL32});
		} else {
			int func_ptr_offset = getVariableOffsetOrThrow(ptr_key, "handleIndirectCall function pointer");
			emitMovFromFrame(func_ptr_reg, func_ptr_offset);
		}
	}

		// Call through function pointer in RAX
		// CALL RAX
	textSectionData.push_back(0xFF); // CALL r/m64
	textSectionData.push_back(0xD0); // ModR/M: RAX

	if (!returns_valueless_void && !op.usesReturnSlot()) {
		if (op.returns_reference || op.return_pointer_depth.is_pointer() || op.returns_member_pointer) {
				// A reference (T& / T&&) or pointer (T*) result is a 64-bit address in
				// RAX, never a by-value aggregate. Store it directly; running SysV struct
				// classification on the referent (e.g. a MEMORY-class Big) would abort the
				// whole function body instead of storing the pointer.
			emitMovToFrameBySize(X64Register::RAX, result_offset, 64);
		} else if (isFloatingPointType(op.returnType())) {
			bool is_float = (op.returnType() == TypeCategory::Float);
			emitFloatMovToFrame(X64Register::XMM0, result_offset, is_float);
		} else {
			emitStoreReturnValue(op.return_type_index, SizeInBits{return_size_bits}, result_offset);
		}
	}

	if (op.returns_reference && op.return_type_index.category() != TypeCategory::Function) {
		registerObjectReferenceCallResult(
			result_offset,
			op.return_type_index,
			op.referenced_value_size_in_bits,
			op.returns_reference,
			op.returns_rvalue_reference);
	}

	regAlloc.reset();
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleTryBegin([[maybe_unused]] const IrInstruction& instruction) {
		// Skip exception handling if disabled
	if (!g_enable_exceptions) {
		return;
	}

		// TryBegin marks the start of a try block
		// Record the current code offset as the start of the try block

	TryBlock try_block;
	try_block.try_start_offset = static_cast<uint32_t>(textSectionData.size()) - current_function_offset_;
	try_block.try_end_offset = 0;  // Will be set in handleTryEnd

	current_function_try_blocks_.push_back(try_block);
	size_t new_index = current_function_try_blocks_.size() - 1;
	try_block_nesting_stack_.push_back(new_index);
	current_try_block_ = &current_function_try_blocks_[new_index];

		// Note: The instruction has a BranchOp typed payload with the handler label,
		// but we don't need it for code generation - we track offsets directly.
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleTryEnd([[maybe_unused]] const IrInstruction& instruction) {
		// Skip exception handling if disabled
	if (!g_enable_exceptions) {
		return;
	}

		// TryEnd marks the end of a try block
		// Record the current code offset as the end of the try block

	if (!try_block_nesting_stack_.empty()) {
		size_t try_index = try_block_nesting_stack_.back();
		try_block_nesting_stack_.pop_back();
		current_function_try_blocks_[try_index].try_end_offset = static_cast<uint32_t>(textSectionData.size()) - current_function_offset_;
		pending_catch_try_index_ = try_index;

			// Restore current_try_block_ to outer try block (if any)
		if (!try_block_nesting_stack_.empty()) {
			current_try_block_ = &current_function_try_blocks_[try_block_nesting_stack_.back()];
		} else {
			current_try_block_ = nullptr;
		}
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::materializeCatchObjectFromRax(const CatchBeginOp& catch_op) {
	if (catch_op.exception_temp.var_number == 0) {
		return;
	}

	int32_t stack_offset = getStackOffsetFromTempVar(catch_op.exception_temp);

	if (g_enable_debug_output) {
		std::cerr << "[DEBUG][Codegen] CatchBegin: is_ref=" << catch_op.is_reference()
				  << " is_rvalue_ref=" << catch_op.is_rvalue_reference()
				  << " type_index=" << catch_op.type_index.index()
				  << " stack_offset=" << stack_offset << std::endl;
	}

	if (catch_op.is_reference() || catch_op.is_rvalue_reference()) {
		if (g_enable_debug_output) {
			std::cerr << "[DEBUG][Codegen] CatchBegin: storing pointer (reference type)" << std::endl;
		}
		emitMovToFrame(X64Register::RAX, stack_offset, 64);
		setReferenceInfo(stack_offset, TypeIndex{0, catch_op.exceptionType()},
						 64,
						 catch_op.is_rvalue_reference(),
						 catch_op.exception_temp);
		return;
	}

	const int type_size_bits = catch_op.exception_size_in_bits.value;
	bool is_builtin = is_builtin_type(catch_op.exceptionType());
	size_t type_size = type_size_bits / 8;

	if (g_enable_debug_output) {
		std::cerr << "[DEBUG][Codegen] CatchBegin: exception_type=" << static_cast<int>(catch_op.exceptionType())
				  << " type_size_bits=" << type_size_bits
				  << " type_size=" << type_size << std::endl;
	}

	if (is_builtin && type_size <= 8 && type_size > 0) {
		if (g_enable_debug_output) {
			std::cerr << "[DEBUG][Codegen] CatchBegin: dereferencing exception value" << std::endl;
		}
		emitMovFromMemory(X64Register::RCX, X64Register::RAX, 0, type_size);
		emitMovToFrameBySize(X64Register::RCX, stack_offset, type_size_bits);
	} else {
		if (g_enable_debug_output) {
			std::cerr << "[DEBUG][Codegen] CatchBegin: storing pointer (struct/large type)" << std::endl;
		}
		emitMovToFrame(X64Register::RAX, stack_offset, 64);
		setReferenceInfo(stack_offset, TypeIndex{0, catch_op.exceptionType()},
						 type_size_bits > 0 ? type_size_bits : 64,
						 false,
						 catch_op.exception_temp);
	}
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::currentFunctionReturnsFloatingPointInXmm0() const {
	const TypeCategory return_cat = current_function_return_type_index_.category();
	const bool is_integer_class_value = current_function_returns_pointer_ || current_function_returns_member_pointer_ || current_function_returns_reference_;
	return return_cat != TypeCategory::Void && isAbiSseRegisterScalar(return_cat, is_integer_class_value) && !current_function_has_hidden_return_param_;
}

template <class TWriterClass> bool IrToObjConverter<TWriterClass>::currentFunctionHasCatchParentReturnValue() const {
	return current_function_return_type_index_.category() != TypeCategory::Void;
}

template <class TWriterClass>
int IrToObjConverter<TWriterClass>::getCatchParentReturnSpillSizeBits() const {
	if (currentFunctionReturnsFloatingPointInXmm0()) {
		return current_function_return_size_in_bits_;
	}

	if (current_function_return_type_index_.category() == TypeCategory::Void ||
		current_function_has_hidden_return_param_ ||
		current_function_returns_reference_) {
		return 64;
	}

	return current_function_return_size_in_bits_ <= 32 ? 32 : 64;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitSavePendingCatchParentReturnValue() {
	if (!currentFunctionHasCatchParentReturnValue()) {
		return;
	}

	int spill_size_bits = getCatchParentReturnSpillSizeBits();
	int32_t catch_return_slot = ensureCatchFuncletReturnSlot();

	if (currentFunctionReturnsFloatingPointInXmm0()) {
		emitFloatMovToFrame(X64Register::XMM0, catch_return_slot, spill_size_bits == 32);
		return;
	}

	emitMovToFrameBySize(X64Register::RAX, catch_return_slot, spill_size_bits);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitRestorePendingCatchParentReturnValue() {
	if (!currentFunctionHasCatchParentReturnValue() || catch_funclet_return_slot_offset_ == 0) {
		return;
	}

	emitRestorePendingCatchParentReturnValue(catch_funclet_return_slot_offset_);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitRestorePendingCatchParentReturnValue(int32_t catch_return_slot_offset) {
	if (!currentFunctionHasCatchParentReturnValue() || catch_return_slot_offset == 0) {
		return;
	}

	int spill_size_bits = getCatchParentReturnSpillSizeBits();
	if (currentFunctionReturnsFloatingPointInXmm0()) {
		emitFloatMovFromFrame(X64Register::XMM0, catch_return_slot_offset, spill_size_bits == 32);
		return;
	}

	emitMovFromFrameBySize(X64Register::RAX, catch_return_slot_offset, spill_size_bits);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleCatchBegin(const IrInstruction& instruction) {
		// Skip exception handling if disabled
	if (!g_enable_exceptions) {
		return;
	}

		// A catch handler is a fresh control-flow entry (landing pad / funclet entry).
		// Runtime register contents here do not correspond to whatever compile-time path
		// happened to be emitted immediately before the handler in the linear text stream.
		// Drop all register-to-stack assumptions so the catch body reloads values from
		// memory instead of reusing stale mappings from earlier code.
	regAlloc.reset();

		// CatchBegin marks the start of a catch handler.
		// Record this catch handler in the most recent try block.
	catch_codegen_context_stack_.push_back(CatchCodegenContext{
		.handler_ref = current_catch_handler_ref_,
		.inside_catch_handler = inside_catch_handler_,
		.in_catch_funclet = in_catch_funclet_,
		.catch_has_pending_parent_return = catch_has_pending_parent_return_,
		.continuation_label = current_catch_continuation_label_,
	});

	if (pending_catch_try_index_ != SIZE_MAX && pending_catch_try_index_ < current_function_try_blocks_.size()) {
			// Get the try block that just ended (tracked by pending_catch_try_index_)
		TryBlock& try_block = current_function_try_blocks_[pending_catch_try_index_];

		CatchHandler handler;
		handler.handler_offset = 0;
		handler.handler_end_offset = 0;
		handler.funclet_entry_offset = static_cast<uint32_t>(textSectionData.size()) - current_function_offset_;
		handler.funclet_end_offset = 0;

			// Extract data from typed payload
		const auto& catch_op = instruction.getTypedPayload<CatchBeginOp>();
		if (try_block.cleanup_vars.empty()) {
			try_block.cleanup_vars = catch_op.cleanup_vars;
		}
		handler.type_index = catch_op.type_index;
		handler.is_const = catch_op.is_const;
		handler.ref_qualifier = catch_op.ref_qualifier;
		handler.is_catch_all = catch_op.is_catch_all;  // Use the flag from IR, not derive from type_index

			// Pre-compute stack offset for exception object during IR processing.
			// This is necessary because variable_scopes may be cleared by the time
			// we call convertExceptionInfoToWriterFormat() during finalization.
			// var_number == 0 indicates catch(...) which has no exception variable,
			// or an unnamed catch parameter like catch(int) without a variable name.
		if (!handler.is_catch_all && catch_op.exception_temp.var_number != 0) {
			handler.catch_obj_stack_offset = getStackOffsetFromTempVar(catch_op.exception_temp);
			registerCanonicalTopFrameOffset(handler.catch_obj_stack_offset);
		} else {
			handler.catch_obj_stack_offset = 0;
		}

		try_block.catch_handlers.push_back(handler);
		current_catch_handler_ = &try_block.catch_handlers.back();
		current_catch_handler_ref_ = ActiveCatchHandlerRef{
			.try_block_index = pending_catch_try_index_,
			.handler_index = try_block.catch_handlers.size() - 1,
		};
	} else {
		current_catch_handler_ = nullptr;
		current_catch_handler_ref_ = ActiveCatchHandlerRef{};
	}

		// Platform-specific landing pad code generation
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
		inside_catch_handler_ = true;

			// ========== Linux/ELF (Itanium C++ ABI) ==========
			// For ELF, handler_offset is the LSDA landing pad address.
			// funclet_entry_offset was assigned the current code position above;
			// set handler_offset to the same value so the LSDA points here.
		if (current_catch_handler_) {
			current_catch_handler_->handler_offset = current_catch_handler_->funclet_entry_offset;
		}

			// Landing pad: call __cxa_begin_catch to get the exception object
			//
			// For try blocks with MULTIPLE catch handlers, the personality routine
			// enters the landing pad with:
			//   RAX = exception object pointer
			//   EDX = selector (type_filter of matched action)
			// We must save these, dispatch to the correct handler based on selector,
			// then call __cxa_begin_catch in the matched handler.
		const auto& catch_op = instruction.getTypedPayload<CatchBeginOp>();

			// Determine handler index within this try block
		size_t handler_index = 0;
		if (pending_catch_try_index_ != SIZE_MAX && pending_catch_try_index_ < current_function_try_blocks_.size()) {
			const TryBlock& try_block = current_function_try_blocks_[pending_catch_try_index_];
			handler_index = try_block.catch_handlers.size() - 1;	 // Just added
		}

		if (handler_index == 0) {
				// First handler: save RAX (exception ptr) and EDX (selector) to stack.
				// These will be used by subsequent handlers for dispatch.
				// We allocate two 8-byte slots for these.
			elf_exc_ptr_offset_ = allocateElfTempStackSlot(8);
			elf_selector_offset_ = allocateElfTempStackSlot(4);

				// mov [rbp+exc_ptr_offset], rax
			emitMovToFrame(X64Register::RAX, elf_exc_ptr_offset_, 64);
				// mov [rbp+selector_offset], edx (32-bit)
			emitMovToFrameBySize(X64Register::RDX, elf_selector_offset_, 32);

				// Phase 1: call destructors for variables declared in the try block scope.
				// These must be destroyed before dispatching to the catch handler.
			for (const auto& cv : catch_op.cleanup_vars) {
				emitInlineDestructorCall(cv);
			}
		}

			// For non-last handlers, emit selector comparison + skip jump.
			// We always emit it (even for potentially-last handlers) because we don't
			// know if more handlers follow. If this IS the last handler, the personality
			// routine guarantees the selector matches, so the JNE never fires.
		if (!catch_op.is_catch_all) {
				// Load selector from stack and compare with this handler's filter.
				// The actual filter value will be patched at function finalization.
				// CMP dword [rbp+offset], imm32
			emitCmpFrameImm32(elf_selector_offset_, 0);	// placeholder 0

				// Record patch position: the IMM32 is at the last 4 bytes we just wrote
			uint32_t filter_patch_pos = static_cast<uint32_t>(textSectionData.size()) - 4;
			elf_catch_filter_patches_.push_back({filter_patch_pos, pending_catch_try_index_, handler_index});

				// JNE catch_end_label (skip this handler if selector doesn't match)
			StringHandle catch_end_handle = StringTable::getOrInternStringHandle(catch_op.catch_end_label);
			textSectionData.push_back(0x0F);	 // Two-byte opcode prefix
			textSectionData.push_back(0x85);	 // JNE rel32
			uint32_t jne_patch = static_cast<uint32_t>(textSectionData.size());
			textSectionData.push_back(0x00);
			textSectionData.push_back(0x00);
			textSectionData.push_back(0x00);
			textSectionData.push_back(0x00);
			pending_branches_.push_back({catch_end_handle, jne_patch});
		}

		// Load exception pointer from the slot saved on entry. Cleanup
		// destructor calls above may clobber RAX.
		emitMovFromFrameBySize(X64Register::RDI, elf_exc_ptr_offset_, 64);
		emitCall("__cxa_begin_catch");

			// Result in RAX is pointer to the actual exception object.
			// Materialize it explicitly so catch variable handling stays uniform.
		materializeCatchObjectFromRax(catch_op);
	} else {
			// ========== Windows/COFF (MSVC ABI) ==========
			// Catch handler is a real FH3 funclet entered with establisher-frame in RDX.
			// Emit a funclet prologue so the runtime can unwind it as an independent
			// range and all frame-relative accesses resolve against the parent frame.
		const auto& catch_op = instruction.getTypedPayload<CatchBeginOp>();

			// Save establisher frame (RDX) to caller's shadow space before push.
			// Clang emits this and the CRT may rely on it during unwinding.
			// mov [rsp+10h], rdx  (48 89 54 24 10)
		textSectionData.push_back(0x48);
		textSectionData.push_back(0x89);
		textSectionData.push_back(0x54);
		textSectionData.push_back(0x24);
		textSectionData.push_back(0x10);
		emitPushReg(X64Register::RBP);
		emitSubRSP(32);

			// For frame-pointer based parent functions, rebuild the same frame pointer from
			// the establisher frame (RDX) so the catch body can keep using normal RBP-relative
			// local/catch-object offsets.
		emitFuncletLeaRbpFromRdx(catch_funclet_lea_rbp_patches_);
		in_catch_funclet_ = true;
		catch_has_pending_parent_return_ = false;
		current_catch_continuation_label_ = StringTable::getOrInternStringHandle(catch_op.continuation_label);

			// Windows FH3 materializes the catch object into the dispCatchObj slot.
			// For reference catches, that slot holds a pointer to the exception object,
			// so later VariableDecl handling must load/dereference it instead of taking
			// the address of the slot itself.
		if (!catch_op.is_catch_all && catch_op.exception_temp.var_number != 0 && catch_op.is_reference()) {
			int32_t stack_offset = getStackOffsetFromTempVar(catch_op.exception_temp, 64);
			setReferenceInfo(
				stack_offset,
				catch_op.type_index,
				catch_op.exception_size_in_bits.value,
				catch_op.is_rvalue_reference(),
				catch_op.exception_temp);
		} else if (!catch_op.is_catch_all && catch_op.exception_temp.var_number != 0) {
			int32_t stack_offset = getStackOffsetFromTempVar(catch_op.exception_temp, 64);
			indirect_stack_info_.erase(stack_offset);
			tempvar_indirect_stack_info_.erase(stack_offset);
			current_function_tempvar_indirect_info_.erase(catch_op.exception_temp.var_number);
			GlobalTempVarMetadataStorage::instance().clearEntry(catch_op.exception_temp.var_number);
		}

		if (current_catch_handler_) {
			current_catch_handler_->handler_offset = static_cast<uint32_t>(textSectionData.size()) - current_function_offset_;
		}
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleCatchEnd(const IrInstruction& instruction) {
		// Skip exception handling if disabled
	if (!g_enable_exceptions) {
		return;
	}

		// CatchEnd marks the end of a catch handler
	if (current_catch_handler_) {
		current_catch_handler_->handler_end_offset = static_cast<uint32_t>(textSectionData.size()) - current_function_offset_;
	}

		// Platform-specific cleanup
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			// ========== Linux/ELF (Itanium C++ ABI) ==========
			// Call __cxa_end_catch to complete exception handling
			// This cleans up the exception object if needed

		emitCall("__cxa_end_catch");
		inside_catch_handler_ = false;

	} else {
			// ========== Windows/COFF (MSVC ABI) ==========
			// Return continuation address in RAX, then emit the funclet epilogue.
			// After the funclet ret, emit a shared fixup stub for the parent-function
			// continuation path so both fallthrough and `return` from inside the catch
			// resume through the same stack/frame restoration sequence.
		flushAllDirtyRegisters();

		StringHandle continuation_handle;
		StringHandle fixup_handle;
		bool use_fixup = false;

		if (instruction.hasTypedPayload()) {
			const auto& catch_end_op = instruction.getTypedPayload<CatchEndOp>();
			continuation_handle = StringTable::getOrInternStringHandle(catch_end_op.continuation_label);
			auto fixup_it = catch_continuation_fixup_map_.find(continuation_handle);
			use_fixup = fixup_it != catch_continuation_fixup_map_.end();

			if (use_fixup) {
				fixup_handle = fixup_it->second;

					// Multiple catch handlers can share a continuation fixup stub. Reserve both
					// spill slots before emitting the first stub so a later handler that returns
					// can reuse the same fixup path safely.
				ensureCatchFuncletReturnSlot();
				ensureCatchFuncletReturnFlagSlot();

					// Normal catch fallthrough must not inherit a stale catch-return flag.
					// The flag is only meaningful when a return statement inside the catch body
					// explicitly sets it and terminates the funclet early. If we reach CatchEnd,
					// we know the catch is continuing normally, so clear the flag now before
					// returning the shared fixup entry address to the CRT.
				emitXorRegReg(X64Register::RCX);
				emitMovToFrame(X64Register::RCX, catch_funclet_return_flag_slot_offset_, 64);

					// LEA RAX, [fixup_label] — return fixup entry address to the CRT
				emitLeaLabelAddress(X64Register::RAX, fixup_handle);
			} else {
				if (catch_funclet_return_flag_slot_offset_ != 0) {
					emitXorRegReg(X64Register::RCX);
					emitMovToFrame(X64Register::RCX, catch_funclet_return_flag_slot_offset_, 64);
				}

					// LEA RAX, [continuation_label] — direct fallthrough continuation
				emitLeaLabelAddress(X64Register::RAX, continuation_handle);
			}
		} else {
			if (catch_funclet_return_flag_slot_offset_ != 0) {
				emitXorRegReg(X64Register::RCX);
				emitMovToFrame(X64Register::RCX, catch_funclet_return_flag_slot_offset_, 64);
			}
			emitXorRegReg(X64Register::RAX);
		}

			// Funclet epilogue
		emitAddRSP(32);
		emitPopReg(X64Register::RBP);
		emitRet();

			// Record funclet end at the actual funclet return point.
		if (current_catch_handler_) {
			current_catch_handler_->funclet_end_offset = static_cast<uint32_t>(textSectionData.size()) - current_function_offset_;
		}

				// Emit catch continuation entry point in parent-function code space.
		if (use_fixup && label_positions_.find(fixup_handle) == label_positions_.end()) {
			label_positions_[fixup_handle] = static_cast<uint32_t>(textSectionData.size());

					// Placeholder SUB RSP is always rewritten to a 7-byte NOP: RcConsolidateFrames
					// resumes with RSP already at the throw-site full frame depth (including any
					// post-SET_FPREG extra allocation). Re-subtracting that extra misplaces RBP.
			catch_continuation_sub_rsp_patches_.push_back(emitSubRSPImm32Placeholder());

					// LEA RBP, [RSP + total_stack] — rebuild the parent frame pointer from the
					// already fully allocated RSP. Re-apply and when the parent realigned RBP.
			catch_continuation_lea_rbp_patches_.push_back(emitLeaFromRSPDisp32Placeholder(X64Register::RBP));
			if (current_function_realigns_rbp_) {
				emitAndImm64(X64Register::RBP, static_cast<uint64_t>(0) - static_cast<uint64_t>(current_function_frame_align_));
			}
			funclet_keeps_unaligned_rbp_ = false;

			emitMovFromFrameBySize(X64Register::RCX, catch_funclet_return_flag_slot_offset_, 64);
			emitTestRegReg(X64Register::RCX);

			uint32_t skip_return_patch = emitJumpIfZeroRel32Placeholder();

			emitXorRegReg(X64Register::RCX);
			emitMovToFrame(X64Register::RCX, catch_funclet_return_flag_slot_offset_, 64);
			if (currentFunctionHasCatchParentReturnValue()) {
				emitRestorePendingCatchParentReturnValue();
			}
			if (current_function_realigns_rbp_) {
				realign_epilogue_add_rsp_patches_.push_back(static_cast<uint32_t>(textSectionData.size()));
				textSectionData.push_back(0x48);
				textSectionData.push_back(0x81);
				textSectionData.push_back(0xC4);
				textSectionData.push_back(0x00);
				textSectionData.push_back(0x00);
				textSectionData.push_back(0x00);
				textSectionData.push_back(0x00);
			} else {
				emitMovRegReg(X64Register::RSP, X64Register::RBP);
			}
			emitPopReg(X64Register::RBP);
			emitRet();

			patchRel32(skip_return_patch, static_cast<uint32_t>(textSectionData.size()));

			emitJmpToLabel(continuation_handle);
		}

		in_catch_funclet_ = false;
		funclet_keeps_unaligned_rbp_ = false;
		catch_has_pending_parent_return_ = false;
		current_catch_continuation_label_ = StringHandle();
	}

	if (current_catch_handler_) {
			// For ELF, record funclet_end_offset here. For Windows/COFF, it was already
			// recorded inside the platform-specific block at the actual funclet end.
		if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			current_catch_handler_->funclet_end_offset = static_cast<uint32_t>(textSectionData.size()) - current_function_offset_;
		}
	}

	if (!catch_codegen_context_stack_.empty()) {
		CatchCodegenContext saved_context = catch_codegen_context_stack_.back();
		catch_codegen_context_stack_.pop_back();
		current_catch_handler_ref_ = saved_context.handler_ref;
		current_catch_handler_ = nullptr;
		if (saved_context.handler_ref.try_block_index != SIZE_MAX &&
			saved_context.handler_ref.try_block_index < current_function_try_blocks_.size()) {
			TryBlock& saved_try_block = current_function_try_blocks_[saved_context.handler_ref.try_block_index];
			if (saved_context.handler_ref.handler_index < saved_try_block.catch_handlers.size()) {
				current_catch_handler_ = &saved_try_block.catch_handlers[saved_context.handler_ref.handler_index];
			}
		}
		inside_catch_handler_ = saved_context.inside_catch_handler;
		in_catch_funclet_ = saved_context.in_catch_funclet;
		catch_has_pending_parent_return_ = saved_context.catch_has_pending_parent_return;
		current_catch_continuation_label_ = saved_context.continuation_label;
	} else {
		current_catch_handler_ = nullptr;
		current_catch_handler_ref_ = ActiveCatchHandlerRef{};
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleThrow(const IrInstruction& instruction) {
		// Skip exception handling if disabled - generate abort() instead
	if (!g_enable_exceptions) {
			// Call abort() to terminate when exceptions are disabled
		emitCall("abort");
		return;
	}

		// Extract data from typed payload
	const auto& throw_op = instruction.getTypedPayload<ThrowOp>();

	size_t exception_size = throw_op.size_in_bytes;
	const StructTypeInfo* thrown_exception_struct_info = nullptr;
	if (const TypeInfo* ti = tryGetTypeInfo(throw_op.type_index))
		thrown_exception_struct_info = ti->getStructInfo();
	if (thrown_exception_struct_info && thrown_exception_struct_info->sizeInBytes().is_set()) {
		const size_t layout_bytes = toSizeT(thrown_exception_struct_info->sizeInBytes());
		if (layout_bytes != 0) {
			exception_size = layout_bytes;
		}
	}
	if (exception_size == 0)
		exception_size = 1;

		// Round exception size up to 8-byte alignment
	if (exception_size > std::numeric_limits<size_t>::max() - 7) {
		throw InternalError("ThrowOp exception size cannot be aligned safely");
	}
	size_t aligned_exception_size = (exception_size + 7) & ~7;

			// Platform-specific exception handling
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			// ========== Linux/ELF (Itanium C++ ABI) ==========
			// Two-step process:
			// 1. Call __cxa_allocate_exception(size_t thrown_size) -> returns void*
			// 2. Copy exception object to allocated memory
			// 3. Call __cxa_throw(void* thrown_object, type_info* tinfo, void (*dest)(void*))
			//
			// System V AMD64 calling convention: RDI, RSI, RDX, RCX, R8, R9

			// Step 1: Call __cxa_allocate_exception(exception_size)
			// Argument: RDI = exception_size
		emitMovImm64(X64Register::RDI, aligned_exception_size);
		emitSubRSP(8); // Align stack to 16 bytes before call
		emitCall("__cxa_allocate_exception");
		emitAddRSP(8); // Clean up alignment

			// Result is in RAX (pointer to allocated exception object)
			// Save it to R15 (callee-saved register)
		emitMovRegReg(X64Register::R15, X64Register::RAX);

		bool exception_constructed = false;
		if (throw_op.type_index.category() == TypeCategory::Struct && throw_op.type_index.is_valid() && !throw_op.value_is_materialized) {
			int32_t exception_ptr_slot = allocateElfTempStackSlot(8);
			emitMovToFrame(X64Register::R15, exception_ptr_slot, 64);

			TypedValue source_value = makeTypedValue(throw_op.type_index, SizeInBits{static_cast<int>(exception_size * 8)}, throw_op.exception_value);
			exception_constructed = emitSameTypeCopyOrMoveConstructorCall(throw_op.type_index, exception_ptr_slot, true, source_value, throw_op.is_rvalue);
		}

				// Step 2: Copy/construct exception object in allocated memory
		if (!exception_constructed && exception_size <= 8) {
				// Small object: load value into RCX and store to [R15]
				// Use IrValue variant to handle TempVar, integer literal, or float literal
			if (std::holds_alternative<double>(throw_op.exception_value)) {
					// Float immediate - convert to bit representation
				double float_val = std::get<double>(throw_op.exception_value);
				uint64_t bits;
				if (exception_size == 4) {
					float f = static_cast<float>(float_val);
					std::memcpy(&bits, &f, sizeof(float));
					bits &= 0xFFFFFFFF; // Clear upper bits
				} else {
					std::memcpy(&bits, &float_val, sizeof(double));
				}
				emitMovImm64(X64Register::RCX, bits);
			} else if (const auto* ull_val = std::get_if<unsigned long long>(&throw_op.exception_value)) {
					// Integer immediate - load directly
				emitMovImm64(X64Register::RCX, *ull_val);
			} else if (std::holds_alternative<TempVar>(throw_op.exception_value)) {
					// TempVar - load from stack
				TempVar temp = std::get<TempVar>(throw_op.exception_value);
				if (temp.var_number != 0) {
					int32_t stack_offset = getStackOffsetFromTempVar(temp);
					emitMovFromFrameBySize(X64Register::RCX, stack_offset, static_cast<int>(exception_size * 8));
				} else {
					emitMovImm64(X64Register::RCX, 0);
				}
			} else if (std::holds_alternative<StringHandle>(throw_op.exception_value) || std::holds_alternative<LocalVarId>(throw_op.exception_value)) {
				const VariableInfo* source_info = findVariableInfo(variableKeyOf(throw_op.exception_value).value());
				if (source_info) {
					emitMovFromFrameBySize(X64Register::RCX, source_info->offset, static_cast<int>(exception_size * 8));
				} else {
					emitMovImm64(X64Register::RCX, 0);
				}
			} else {
					// StringHandle is not a valid exception value type - IrValue includes it for
					// other contexts (like variable names), but throw expressions only use TempVar
					// or immediate values. Default to zero as a safety fallback.
				emitMovImm64(X64Register::RCX, 0);
			}
				// Store exception value to allocated memory [R15 + 0]
			emitStoreToMemory(textSectionData, X64Register::RCX, X64Register::R15, 0, static_cast<int>(exception_size));
		} else if (!exception_constructed) {
				// Large object: memory-to-memory copy (must be TempVar)
			if (std::holds_alternative<TempVar>(throw_op.exception_value)) {
				TempVar temp = std::get<TempVar>(throw_op.exception_value);
				if (temp.var_number != 0) {
					int32_t stack_offset = getStackOffsetFromTempVar(temp);
					emitLeaFromFrame(X64Register::RSI, stack_offset);
				} else {
					emitXorRegReg(X64Register::RSI);
				}
			} else if (std::holds_alternative<StringHandle>(throw_op.exception_value) || std::holds_alternative<LocalVarId>(throw_op.exception_value)) {
				const VariableInfo* source_info = findVariableInfo(variableKeyOf(throw_op.exception_value).value());
				if (source_info) {
					emitLeaFromFrame(X64Register::RSI, source_info->offset);
				} else {
					emitXorRegReg(X64Register::RSI);
				}
			} else {
					// Large objects can only be TempVars - immediates and StringHandles are not valid here
				emitXorRegReg(X64Register::RSI);
			}
				// RDI = destination (allocated memory in R15)
			emitMovRegReg(X64Register::RDI, X64Register::R15);
				// RCX = count
			emitMovImm64(X64Register::RCX, exception_size);
				// Copy: rep movsb
			emitRepMovsb();
		}

			// Step 3: Call __cxa_throw(thrown_object, tinfo, destructor)
			// RDI = thrown_object (from __cxa_allocate_exception, now in R15)
		emitMovRegReg(X64Register::RDI, X64Register::R15);

			// RSI = type_info* - generate type_info for the thrown type
		std::string typeinfo_symbol;
		TypeCategory exception_type = throw_op.exceptionType();

				// Check if it's a built-in type or user-defined type
		if (thrown_exception_struct_info) {
					// Use hierarchy-aware overload so derived exceptions get __si/__vmi typeinfo
			typeinfo_symbol = writer.get_or_create_class_typeinfo(thrown_exception_struct_info);
		} else if (exception_type != TypeCategory::Void) {
				// Built-in type (int, float, etc.) - use the Type enum directly
			typeinfo_symbol = writer.get_or_create_builtin_typeinfo(exception_type);
		}

		if (!typeinfo_symbol.empty()) {
				// Load address of type_info into RSI using RIP-relative LEA
			emitLeaRipRelativeWithRelocation(X64Register::RSI, typeinfo_symbol);
		} else {
				// Unknown type, use NULL
			emitXorRegReg(X64Register::RSI);
		}

			// RDX = destructor function pointer (NULL for POD types; for class types,
			// pass the complete-object destructor so __cxa_end_catch can call it when
			// the exception object's refcount reaches zero).
		std::string destructor_symbol;
		if (thrown_exception_struct_info) {
			destructor_symbol = buildDestructorMangledName(*thrown_exception_struct_info, NameMangling::DestructorVariant::CompleteObject);
		}
		if (!destructor_symbol.empty()) {
			emitLeaRipRelativeWithRelocation(X64Register::RDX, destructor_symbol);
		} else {
			emitXorRegReg(X64Register::RDX);
		}

		emitCall("__cxa_throw");
			// Note: __cxa_throw never returns

	} else {
			// ========== Windows/COFF (MSVC ABI) ==========
			// Single-step process:
			// Call _CxxThrowException(void* pExceptionObject, _ThrowInfo* pThrowInfo)
			//
			// Windows x64 calling convention: RCX, RDX, R8, R9

			// Allocate a frame-relative slot for the exception object.
			// Using [RSP+32] is unsafe because it can overlap with the saved RBP
			// when the stack frame is small (e.g., a function that only throws).
			// Instead, allocate a proper slot via the temp var mechanism.
			//
			// _CxxThrowException's prologue saves RBX/RSI into the caller's
			// [RSP+18h]/[RSP+20h] home area. A throw slot that lands in that
			// window is overwritten before RaiseException snapshots the object,
			// so cross-TU catch-by-value/ref copies zeros. Keep 32 bytes of
			// stack below the slot (MSVC places the object at [RSP+20h]+).
		if (aligned_exception_size > static_cast<size_t>(INT_MAX)) {
			throw InternalError("Windows throw object exceeds the target stack displacement range");
		}
		const int64_t throw_temp_size = static_cast<int64_t>(aligned_exception_size);
		const int64_t throw_slot_frame_offset = static_cast<int64_t>(current_function_named_vars_size_) +
			next_temp_var_offset_ + throw_temp_size;
		const int64_t next_temp_offset = static_cast<int64_t>(next_temp_var_offset_) + throw_temp_size + 32;
		const int64_t required_frame_size = static_cast<int64_t>(current_function_named_vars_size_) + next_temp_offset;
		if (throw_slot_frame_offset <= 0 || throw_slot_frame_offset > INT_MAX ||
			next_temp_offset < 0 || next_temp_offset > INT_MAX ||
			required_frame_size < 0 || required_frame_size > INT_MAX) {
			throw InternalError("Windows throw storage exceeds the target stack displacement range");
		}
		next_temp_var_offset_ = static_cast<int32_t>(next_temp_offset);
		int32_t throw_slot_offset = -static_cast<int32_t>(throw_slot_frame_offset);
			// Extend scope_stack_space to account for this allocation
		if (!variable_scopes.empty()) {
			auto& scope = variable_scopes.back();
			if (required_frame_size > -static_cast<int64_t>(scope.scope_stack_space)) {
				scope.scope_stack_space = -static_cast<int32_t>(required_frame_size);
			}
		}

		bool exception_constructed = false;
		if (throw_op.type_index.category() == TypeCategory::Struct && throw_op.type_index.is_valid() && !throw_op.value_is_materialized) {
			TypedValue source_value = makeTypedValue(throw_op.type_index, SizeInBits{static_cast<int>(exception_size * 8)}, throw_op.exception_value);
			exception_constructed = emitSameTypeCopyOrMoveConstructorCall(throw_op.type_index, throw_slot_offset, false, source_value, throw_op.is_rvalue);
		}

				// Copy/construct exception object to frame slot at [RBP+throw_slot_offset]
		if (!exception_constructed && exception_size <= 8) {
				// Small object: load into RAX and store
			if (std::holds_alternative<TempVar>(throw_op.exception_value)) {
				TempVar temp = std::get<TempVar>(throw_op.exception_value);
				if (temp.var_number != 0) {
					int32_t stack_offset = getStackOffsetFromTempVar(temp);
					emitMovFromFrameBySize(X64Register::RAX, stack_offset, static_cast<int>(exception_size * 8));
				} else {
					emitMovImm64(X64Register::RAX, 0);
				}
			} else if (std::holds_alternative<StringHandle>(throw_op.exception_value) || std::holds_alternative<LocalVarId>(throw_op.exception_value)) {
				const VariableInfo* source_info = findVariableInfo(variableKeyOf(throw_op.exception_value).value());
				if (source_info) {
					emitMovFromFrameBySize(X64Register::RAX, source_info->offset, static_cast<int>(exception_size * 8));
				} else {
					emitMovImm64(X64Register::RAX, 0);
				}
			} else if (const auto* ull_val = std::get_if<unsigned long long>(&throw_op.exception_value)) {
				emitMovImm64(X64Register::RAX, *ull_val);
			} else if (std::holds_alternative<double>(throw_op.exception_value)) {
				double float_val = std::get<double>(throw_op.exception_value);
				uint64_t bits;
				if (exception_size == 4) {
					float f = static_cast<float>(float_val);
					std::memcpy(&bits, &f, sizeof(float));
					bits &= 0xFFFFFFFF;
				} else {
					std::memcpy(&bits, &float_val, sizeof(double));
				}
				emitMovImm64(X64Register::RAX, bits);
			} else {
				emitMovImm64(X64Register::RAX, 0);
			}
			emitMovToFrame(X64Register::RAX, throw_slot_offset, static_cast<int>(exception_size * 8));
		} else if (!exception_constructed) {
				// Large object: use memory-to-memory copy (must be TempVar)
			if (std::holds_alternative<TempVar>(throw_op.exception_value)) {
				TempVar temp = std::get<TempVar>(throw_op.exception_value);
				if (temp.var_number != 0) {
					int32_t stack_offset = getStackOffsetFromTempVar(temp);
					emitLeaFromFrame(X64Register::RSI, stack_offset);
				} else {
					emitXorRegReg(X64Register::RSI);
				}
			} else if (std::holds_alternative<StringHandle>(throw_op.exception_value) || std::holds_alternative<LocalVarId>(throw_op.exception_value)) {
				const VariableInfo* source_info = findVariableInfo(variableKeyOf(throw_op.exception_value).value());
				if (source_info) {
					emitLeaFromFrame(X64Register::RSI, source_info->offset);
				} else {
					emitXorRegReg(X64Register::RSI);
				}
			} else {
				emitXorRegReg(X64Register::RSI);
			}
			emitLeaFromFrame(X64Register::RDI, throw_slot_offset);
			emitMovImm64(X64Register::RCX, exception_size);
			emitRepMovsb();
		}

				// Set up arguments for _CxxThrowException
				// RCX (first argument) = pointer to exception object on the frame
		emitLeaFromFrame(X64Register::RCX, throw_slot_offset);
				// RDX (second argument) = pointer to _ThrowInfo metadata
		std::string throw_type_name;
		std::string throw_destructor_symbol;
		const StructTypeInfo* thrown_struct_info = thrown_exception_struct_info;
		if (thrown_struct_info) {
			if (const TypeInfo* thrown_ti = tryGetTypeInfo(throw_op.type_index))
				throw_type_name = std::string(StringTable::getStringView(thrown_ti->name()));
			throw_destructor_symbol = buildDestructorMangledName(*thrown_struct_info, NameMangling::DestructorVariant::CompleteObject);
		} else {
			throw_type_name = std::string(getTypeName(throw_op.exceptionType()));
		}

		std::string throw_info_symbol;
		if (!throw_type_name.empty() && throw_type_name != "void") {
			bool is_simple_type = (thrown_struct_info == nullptr);
			throw_info_symbol = writer.get_or_create_exception_throw_info(throw_type_name, exception_size, is_simple_type, throw_destructor_symbol, thrown_struct_info);
		}

		if (!throw_info_symbol.empty()) {
			emitLeaRipRelativeWithRelocation(X64Register::RDX, throw_info_symbol);
		} else {
			emitXorRegReg(X64Register::RDX);
		}

		emitCall("_CxxThrowException");
			// _CxxThrowException is [[noreturn]], but the call pushes a return address on the stack.
			// That return address must fall WITHIN this function's PDATA range [begin, end).
			// Without the int3, return_addr == PDATA_end (exclusive boundary) → the unwinder
			// cannot find this function's PDATA and skips main's try/catch.
			// Emitting int 3 extends the function code by 1 byte so return_addr < PDATA_end.
		textSectionData.push_back(static_cast<char>(0xCC)); // int 3 (unreachable)
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleRethrow([[maybe_unused]] const IrInstruction& instruction) {
		// Skip exception handling if disabled - generate abort() instead
	if (!g_enable_exceptions) {
			// Call abort() to terminate when exceptions are disabled
		emitCall("abort");
		return;
	}

		// Platform-specific rethrow implementation
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			// ========== Linux/ELF (Itanium C++ ABI) ==========
			// Call __cxa_rethrow() with no arguments.
			// throw; is always executed inside a catch handler (landing pad).
			// The unwinder restores RSP = CFA before jumping to the landing pad,
			// which leaves RSP 16-byte aligned (CFA = RBP + 16, RBP even-aligned).
			// Do NOT emit sub rsp,8 here — that would misalign RSP and crash
			// movaps instructions inside _Unwind_RaiseException.
		emitCall("__cxa_rethrow");
			// Note: __cxa_rethrow never returns

	} else {
			// ========== Windows/COFF (MSVC ABI) ==========
			// Call _CxxThrowException(NULL, NULL) to rethrow current exception
			// Windows x64 calling convention: RCX, RDX

			// Set up arguments for _CxxThrowException to rethrow current exception
			// RCX (first argument) = NULL (rethrow current exception object)
		emitXorRegReg(X64Register::RCX);
			// RDX (second argument) = NULL (rethrow uses current throw info)
		emitXorRegReg(X64Register::RDX);

		emitCall("_CxxThrowException");
			// Same PDATA range fix: emit int 3 so the return address is within the function range.
		textSectionData.push_back(static_cast<char>(0xCC)); // int 3 (unreachable)
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitFuncletLeaRbpFromRdx(std::vector<uint32_t>& patch_list) {
		// Encoding: 48 8D AA XX XX XX XX (REX.W LEA RBP, [RDX+disp32])
		// EstablisherFrame is RSP for realigned frames (FrameReg=0). Recreate the pre-and
		// frame top so positive/home/catch-object slots match CRT dispCatchObj math.
		// Do not and here: over-aligned locals use access-time (RBP & -align) in funclets.
	patch_list.push_back(static_cast<uint32_t>(textSectionData.size()));
	textSectionData.push_back(0x48); // REX.W
	textSectionData.push_back(0x8D); // LEA
	textSectionData.push_back(0xAA); // ModR/M: mod=10, reg=101(RBP), r/m=010(RDX)
	textSectionData.push_back(0x00); // disp32 placeholder (patched at function end)
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	if (current_function_realigns_rbp_) {
		funclet_keeps_unaligned_rbp_ = true;
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitInlineDestructorCall(const std::pair<StringHandle, VariableKey>& cleanup_var) {
	emitInlineDestructorCall(CleanupAction{cleanup_var.first, cleanup_var.second, false, LocalVarId{}});
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitInlineDestructorCall(const CleanupAction& cleanup_action) {
	const StringHandle struct_name_h = cleanup_action.struct_name;
	LocalVarId flag_id = cleanup_action.construction_flag_id;
	if (!cleanup_action.is_hidden_return_slot) {
		if (const auto* local_id = std::get_if<LocalVarId>(&cleanup_action.variable_key)) {
			flag_id = *local_id;
		}
	}
	const auto flag_it = flag_id.value != 0
		? construction_flag_offsets_.find(flag_id.value)
		: construction_flag_offsets_.end();
	std::optional<uint32_t> skip_destructor_patch;
	if (flag_it != construction_flag_offsets_.end()) {
		emitCmpFrameImm32(flag_it->second, 0);
		skip_destructor_patch = emitJumpIfZeroRel32Placeholder();
	}
	const auto owner_flag_it = cleanup_action.skip_if_constructed_id.value != 0
		? construction_flag_offsets_.find(cleanup_action.skip_if_constructed_id.value)
		: construction_flag_offsets_.end();
	std::optional<uint32_t> owner_constructed_patch;
	if (owner_flag_it != construction_flag_offsets_.end()) {
		emitCmpFrameImm32(owner_flag_it->second, 0);
		owner_constructed_patch = emitJumpIfNonZeroRel32Placeholder();
	}

	X64Register this_reg = getIntParamReg<TWriterClass>(0);
	if (cleanup_action.is_hidden_return_slot) {
		auto return_slot_it = variable_scopes.back().variables.find(StringTable::getOrInternStringHandle("__return_slot"));
		if (return_slot_it == variable_scopes.back().variables.end()) {
			throw InternalError("Hidden return-slot cleanup has no hidden return slot");
		}
		emitMovFromFrame(this_reg, return_slot_it->second.offset);
	} else {
		const VariableInfo* var_info = findVariableInfo(cleanup_action.variable_key);
		if (!var_info) {
			FLASH_LOG(Codegen, Warning, "emitInlineDestructorCall: variable not found: ",
					  (std::holds_alternative<StringHandle>(cleanup_action.variable_key)
						   ? std::string_view(StringTable::getStringView(std::get<StringHandle>(cleanup_action.variable_key)))
						   : std::string_view("<local id>")));
			return;
		}
		if (cleanup_action.object_is_pointer || nrvo_local_offsets_.contains(var_info->offset)) {
			emitMovFromFrame(this_reg, var_info->offset);
		} else {
			emitLeaFromFrame(this_reg, var_info->offset);
		}
		if (cleanup_action.base_class_offset != 0) {
			emitAddImmToReg(textSectionData, this_reg, cleanup_action.base_class_offset);
		}
	}

	const auto variant = cleanup_action.call_base_object_variant
		? NameMangling::DestructorVariant::BaseObject
		: NameMangling::DestructorVariant::CompleteObject;
	auto mangled_name = buildDestructorMangledNameFromString(StringTable::getStringView(struct_name_h), variant);
	emitCall(mangled_name);
	regAlloc.invalidateCallerSavedRegisters();
	if (flag_it != construction_flag_offsets_.end()) {
		emitMovDwordImmToFrame(flag_it->second, 0);
	}
	if (owner_constructed_patch.has_value()) {
		patchRel32(*owner_constructed_patch, static_cast<uint32_t>(textSectionData.size()));
	}
	if (skip_destructor_patch.has_value()) {
		patchRel32(*skip_destructor_patch, static_cast<uint32_t>(textSectionData.size()));
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitWindowsCleanupFuncletsAndPopulateUnwindMap() {
	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
		return;
	} else {
		current_function_unwind_map_.clear();
		size_t cleanup_funclet_index = 0;

		auto emitCleanupFunclet = [&](std::span<const CleanupAction> cleanup_vars) -> StringHandle {
			if (cleanup_vars.empty() || !current_function_mangled_name_.isValid()) {
				return StringHandle();
			}

			StringBuilder sb;
			sb.append("$unwind$")
				.append(StringTable::getStringView(current_function_mangled_name_))
				.append("$")
				.append(static_cast<uint64_t>(cleanup_funclet_index++));
			std::string symbol_name = std::string(sb.commit());
			StringHandle symbol_handle = StringTable::getOrInternStringHandle(symbol_name);

			uint32_t funclet_offset = static_cast<uint32_t>(textSectionData.size()) - current_function_offset_;
			writer.add_static_text_symbol(symbol_name, current_function_offset_ + funclet_offset);

			emitPushReg(X64Register::RBP);
			emitSubRSP(32);
					// Cleanup funclets receive the parent establisher frame in RDX.
					// Reconstruct the parent RBP so frame-relative local offsets match the
					// parent function's normal codegen.
			emitFuncletLeaRbpFromRdx(cleanup_funclet_lea_rbp_patches_);

			for (const auto& cv : cleanup_vars) {
				emitInlineDestructorCall(cv);
			}

			emitAddRSP(32);
			emitPopReg(X64Register::RBP);
			emitRet();
			funclet_keeps_unaligned_rbp_ = false;
			return symbol_handle;
		};

		auto populateCleanupChain = [&](std::span<const CleanupAction> cleanup_vars,
										int32_t head_state,
										int32_t tail_to_state) {
			if (cleanup_vars.empty() || head_state < 0) {
				return;
			}
			if (static_cast<size_t>(head_state) >= current_function_unwind_map_.size()) {
				return;
			}

			std::vector<StringHandle> actions;
			actions.reserve(cleanup_vars.size());
			for (const auto& cleanup_var : cleanup_vars) {
				std::vector<CleanupAction> single_cleanup_var;
				single_cleanup_var.push_back(cleanup_var);
				actions.push_back(emitCleanupFunclet(single_cleanup_var));
			}

			if (actions.empty() || !actions.front().isValid()) {
				return;
			}

			size_t extra_state_start = current_function_unwind_map_.size();
			if (cleanup_vars.size() > 1) {
				current_function_unwind_map_.resize(current_function_unwind_map_.size() + cleanup_vars.size() - 1);
			}

			current_function_unwind_map_[static_cast<size_t>(head_state)].action = actions.front();
			current_function_unwind_map_[static_cast<size_t>(head_state)].to_state =
				cleanup_vars.size() > 1 ? static_cast<int32_t>(extra_state_start) : tail_to_state;

			for (size_t i = 1; i < cleanup_vars.size(); ++i) {
				int32_t state_index = static_cast<int32_t>(extra_state_start + (i - 1));
				int32_t next_to_state = tail_to_state;
				if (i + 1 < cleanup_vars.size()) {
					next_to_state = state_index + 1;
				}
				current_function_unwind_map_[static_cast<size_t>(state_index)] = {next_to_state, actions[i]};
			}
		};

		if (current_function_try_blocks_.empty()) {
			if (!pending_windows_function_cleanup_vars_.empty()) {
				current_function_unwind_map_.assign(1, UnwindMapEntry{});
				populateCleanupChain(pending_windows_function_cleanup_vars_, 0, -1);
				if (!current_function_unwind_map_[0].action.isValid()) {
					current_function_unwind_map_.clear();
				}
			}
			pending_windows_function_cleanup_vars_.clear();
			return;
		}

		std::vector<size_t> sorted_indices(current_function_try_blocks_.size());
		for (size_t i = 0; i < sorted_indices.size(); ++i) {
			sorted_indices[i] = i;
		}
		std::sort(sorted_indices.begin(), sorted_indices.end(), [&](size_t a, size_t b) {
			uint32_t range_a = current_function_try_blocks_[a].try_end_offset - current_function_try_blocks_[a].try_start_offset;
			uint32_t range_b = current_function_try_blocks_[b].try_end_offset - current_function_try_blocks_[b].try_start_offset;
			return range_a < range_b;
		});

		std::vector<int> parent_index(sorted_indices.size(), -1);
		for (size_t i = 0; i < sorted_indices.size(); ++i) {
			const auto& inner = current_function_try_blocks_[sorted_indices[i]];
			for (size_t j = i + 1; j < sorted_indices.size(); ++j) {
				const auto& outer = current_function_try_blocks_[sorted_indices[j]];
				if (outer.try_start_offset <= inner.try_start_offset && inner.try_end_offset <= outer.try_end_offset) {
					parent_index[i] = static_cast<int>(j);
					break;
				}
			}
		}

		std::vector<int32_t> try_low_by_sorted_index(sorted_indices.size(), -1);
		int32_t next_state = 0;
		for (int i = static_cast<int>(sorted_indices.size()) - 1; i >= 0; --i) {
			try_low_by_sorted_index[i] = next_state++;
		}

		std::vector<std::vector<int32_t>> catch_states_by_sorted_index(sorted_indices.size());
		for (size_t i = 0; i < sorted_indices.size(); ++i) {
			const auto& try_block = current_function_try_blocks_[sorted_indices[i]];
			catch_states_by_sorted_index[i].reserve(try_block.catch_handlers.size());
			for ([[maybe_unused]] const auto& handler : try_block.catch_handlers) {
				catch_states_by_sorted_index[i].push_back(next_state++);
			}
		}

		current_function_unwind_map_.assign(static_cast<size_t>(next_state), UnwindMapEntry{});

		// Function-scope cleanups run after the dtors of every scope a throwing
		// statement is nested in. A function with try blocks currently registers
		// only the per-try cleanups, so an exception escaping a top-level try
		// never destroys an object constructed before that try. Append the
		// function-scope cleanup chain and make it the unwind tail of a top-level
		// try that has no cleanup landing of its own: a landing is entered with
		// the unwind target set by the runtime, so chaining function-scope dtors
		// behind it would also destroy them on a matched same-function catch.
		bool needs_function_cleanup_tail = false;
		for (size_t i = 0; i < sorted_indices.size(); ++i) {
			if (parent_index[i] < 0 && current_function_try_blocks_[sorted_indices[i]].cleanup_vars.empty()) {
				needs_function_cleanup_tail = true;
				break;
			}
		}

		int32_t function_cleanup_state = -1;
		if (needs_function_cleanup_tail && !pending_windows_function_cleanup_vars_.empty()) {
			const int32_t function_cleanup_state_start = next_state;
			// populateCleanupChain() appends the remaining chain states itself.
			current_function_unwind_map_.resize(static_cast<size_t>(next_state) + 1);
			populateCleanupChain(pending_windows_function_cleanup_vars_, function_cleanup_state_start, -1);
			if (current_function_unwind_map_[static_cast<size_t>(function_cleanup_state_start)].action.isValid()) {
				function_cleanup_state = function_cleanup_state_start;
			} else {
				current_function_unwind_map_.resize(static_cast<size_t>(next_state));
			}
		}

		for (size_t i = 0; i < sorted_indices.size(); ++i) {
			const auto& try_block = current_function_try_blocks_[sorted_indices[i]];

			int32_t to_state = -1;
			if (parent_index[i] >= 0) {
				to_state = try_low_by_sorted_index[parent_index[i]];
			} else if (try_block.cleanup_vars.empty()) {
				to_state = function_cleanup_state;
			}

			current_function_unwind_map_[static_cast<size_t>(try_low_by_sorted_index[i])].to_state = to_state;
			for (int32_t catch_state : catch_states_by_sorted_index[i]) {
				current_function_unwind_map_[static_cast<size_t>(catch_state)].to_state = to_state;
			}

			std::vector<CleanupAction> try_cleanup_actions;
			try_cleanup_actions.reserve(try_block.cleanup_vars.size());
			for (const auto& [cleanup_struct, cleanup_key] : try_block.cleanup_vars) {
				try_cleanup_actions.push_back(CleanupAction{cleanup_struct, cleanup_key, false, LocalVarId{}});
			}
			populateCleanupChain(try_cleanup_actions, try_low_by_sorted_index[i], to_state);
		}

		pending_windows_function_cleanup_vars_.clear();
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitJmpToLabel(StringHandle target_label) {
	textSectionData.push_back(0xE9); // JMP rel32

	uint32_t patch_position = static_cast<uint32_t>(textSectionData.size());

	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);

	pending_branches_.push_back({target_label, patch_position});
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emitLeaLabelAddress(X64Register destination_register, StringHandle target_label) {
	uint32_t patch_position = emitLeaRipRelative(destination_register);
	pending_branches_.push_back({target_label, patch_position});
}

template <class TWriterClass>
uint32_t IrToObjConverter<TWriterClass>::emitJumpIfZeroRel32Placeholder() {
	textSectionData.push_back(0x0F); // Two-byte opcode prefix
	textSectionData.push_back(0x84); // JZ rel32

	uint32_t patch_position = static_cast<uint32_t>(textSectionData.size());

	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);

	return patch_position;
}

template <class TWriterClass>
uint32_t IrToObjConverter<TWriterClass>::emitJumpIfNonZeroRel32Placeholder() {
	textSectionData.push_back(0x0F); // Two-byte opcode prefix
	textSectionData.push_back(0x85); // JNZ rel32

	uint32_t patch_position = static_cast<uint32_t>(textSectionData.size());
	for (int i = 0; i < 4; ++i) {
		textSectionData.push_back(0x00);
	}
	return patch_position;
}

template <class TWriterClass>
uint32_t IrToObjConverter<TWriterClass>::emitSubRSPImm32Placeholder() {
	textSectionData.push_back(0x48); // REX.W
	textSectionData.push_back(0x81); // SUB r/m64, imm32
	textSectionData.push_back(0xEC); // ModR/M: RSP

	uint32_t patch_position = static_cast<uint32_t>(textSectionData.size());

	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);

	return patch_position;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::patchCatchContinuationExtraStackToNop() {
		// RcConsolidateFrames / the catch-funclet return resume at the throw-site RSP,
		// which already includes any extra allocation below the SET_FPREG establisher.
		// The placeholder SUB RSP, imm32 must become a NOP rather than re-applying that extra.
	static constexpr std::array<uint8_t, 7> kSevenByteNop = {0x0F, 0x1F, 0x80, 0x00, 0x00, 0x00, 0x00};
	for (auto fixup_patch_offset : catch_continuation_sub_rsp_patches_) {
		uint32_t insn_offset = fixup_patch_offset - 3;
		for (size_t i = 0; i < kSevenByteNop.size(); ++i) {
			textSectionData[insn_offset + i] = kSevenByteNop[i];
		}
	}
	catch_continuation_sub_rsp_patches_.clear();
}

template <class TWriterClass>
uint32_t IrToObjConverter<TWriterClass>::emitLeaFromRSPDisp32Placeholder(X64Register destination_register) {
	uint8_t rex = 0x48; // REX.W
	if (static_cast<uint8_t>(destination_register) >= 8) {
		rex |= 0x04; // REX.R
	}

	textSectionData.push_back(rex);
	textSectionData.push_back(0x8D); // LEA
	textSectionData.push_back(static_cast<uint8_t>(0x84 | ((static_cast<uint8_t>(destination_register) & 0x07) << 3)));
	textSectionData.push_back(0x24); // SIB: base=RSP, no index

	uint32_t patch_position = static_cast<uint32_t>(textSectionData.size());

	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);

	return patch_position;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::patchRel32(uint32_t patch_position, uint32_t target_position) {
	int32_t relative_offset = static_cast<int32_t>(target_position) - static_cast<int32_t>(patch_position + 4);
	textSectionData[patch_position + 0] = static_cast<uint8_t>(relative_offset & 0xFF);
	textSectionData[patch_position + 1] = static_cast<uint8_t>((relative_offset >> 8) & 0xFF);
	textSectionData[patch_position + 2] = static_cast<uint8_t>((relative_offset >> 16) & 0xFF);
	textSectionData[patch_position + 3] = static_cast<uint8_t>((relative_offset >> 24) & 0xFF);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleElfCatchNoMatch([[maybe_unused]] const IrInstruction& instruction) {
	if (!g_enable_exceptions)
		return;

	if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
		return;	// Windows handles "no match" differently (funclets + RtlUnwindEx)
	}

	if (elf_exc_ptr_offset_ == 0)
		return;	// No active landing pad context

			// Generate a unique label for this function's cleanup LP entry point
	std::string lp_label = "__elf_no_match_lp_" + std::to_string(current_function_offset_);
	elf_no_match_lp_label_ = StringTable::getOrInternStringHandle(lp_label);

			// Load the saved _Unwind_Exception* from the landing-pad-entry save slot into RAX.
			// handleFunctionCleanupLP() (or the stub below) expects RAX = exception pointer.
	emitMovFromFrameBySize(X64Register::RAX, elf_exc_ptr_offset_, 64);

			// JMP __elf_no_match_lp_<n>  (forward reference, resolved at function end)
	emitJmpToLabel(elf_no_match_lp_label_);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleFunctionCleanupLP(const IrInstruction& instruction) {
	if (!g_enable_exceptions)
		return;

	const auto& op = instruction.getTypedPayload<FunctionCleanupLPOp>();

	if constexpr (!std::is_same_v<TWriterClass, ElfFileWriter>) {
		if (!op.cleanup_actions.empty()) {
			pending_windows_function_cleanup_vars_ = op.cleanup_actions;
		}
		return;
	}

			// If handleElfCatchNoMatch() set a forward-reference label, define it here
			// so the "no catch matched" JMP enters the cleanup LP at the right place.
	if (elf_no_match_lp_label_.isValid()) {
		label_positions_[elf_no_match_lp_label_] = static_cast<uint32_t>(textSectionData.size());
		elf_no_match_lp_label_ = StringHandle();
	}

	if (op.cleanup_actions.empty()) {
		if (current_function_is_noexcept_) {
			current_function_cleanup_lp_offset_ = static_cast<uint32_t>(textSectionData.size()) - current_function_offset_;
		}

				// No local dtors — tail directly to the appropriate exception-escape helper.
				// MOV RDI, RAX  (RAX = _Unwind_Exception* set by either path above)
		emitMovRegReg(X64Register::RDI, X64Register::RAX);
		emitCall(current_function_is_noexcept_ ? "__cxa_call_terminate" : "_Unwind_Resume");
		return;
	}

			// Record the offset of this cleanup landing pad within the function
	current_function_cleanup_lp_offset_ = static_cast<uint32_t>(textSectionData.size()) - current_function_offset_;

			// Flush any dirty virtual registers before the LP code
	flushAllDirtyRegisters();

			// Allocate a frame slot to save the _Unwind_Exception* arriving in RAX
	int32_t exc_save_offset = allocateElfTempStackSlot(8);

			// Save _Unwind_Exception* (RAX) to frame slot
	emitMovToFrame(X64Register::RAX, exc_save_offset, 64);

			// Call each destructor in LIFO order (already in LIFO order in cleanup_actions)
	for (const auto& cv : op.cleanup_actions) {
		emitInlineDestructorCall(cv);
	}

			// Load saved exception ptr into RDI (first arg on Linux) and continue exception escape.
	emitMovFromFrameBySize(X64Register::RDI, exc_save_offset, 64);
	emitCall(current_function_is_noexcept_ ? "__cxa_call_terminate" : "_Unwind_Resume");
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleSehTryBegin([[maybe_unused]] const IrInstruction& instruction) {
		// SehTryBegin marks the start of a __try block
		// Create a new SEH try block and record the current code offset

	SehTryBlock seh_try_block;
	seh_try_block.try_start_offset = static_cast<uint32_t>(textSectionData.size()) - current_function_offset_;
	seh_try_block.try_end_offset = 0;  // Will be set in handleSehTryEnd

	current_function_seh_try_blocks_.push_back(seh_try_block);
	seh_try_block_stack_.push_back(current_function_seh_try_blocks_.size() - 1);

	FLASH_LOG(Codegen, Debug, "SEH __try block begin at offset ", seh_try_block.try_start_offset);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleSehTryEnd([[maybe_unused]] const IrInstruction& instruction) {
		// SehTryEnd marks the end of a __try block
		// Record the current code offset as the end of the SEH try block

	if (!seh_try_block_stack_.empty()) {
		auto& block = current_function_seh_try_blocks_[seh_try_block_stack_.back()];
		block.try_end_offset = static_cast<uint32_t>(textSectionData.size()) - current_function_offset_;

		FLASH_LOG(Codegen, Debug, "SEH __try block end at offset ", block.try_end_offset);

			// Don't pop from stack yet - we need the block for the handler
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleSehExceptBegin(const IrInstruction& instruction) {
		// SehExceptBegin marks the start of a __except handler
		// Record this handler in the most recent SEH try block

	const auto& except_op = instruction.getTypedPayload<SehExceptBeginOp>();

	if (!seh_try_block_stack_.empty()) {
		auto& block = current_function_seh_try_blocks_[seh_try_block_stack_.back()];
		SehExceptHandler handler;
		handler.handler_offset = static_cast<uint32_t>(textSectionData.size()) - current_function_offset_;
		handler.filter_result = except_op.filter_result.var_number;
		handler.is_constant_filter = except_op.is_constant_filter;
		handler.constant_filter_value = except_op.constant_filter_value;

			// For non-constant filters, use the most recently recorded filter funclet offset
		if (!except_op.is_constant_filter) {
			handler.filter_funclet_offset = current_seh_filter_funclet_offset_;
		}

		block.except_handler = handler;

		FLASH_LOG(Codegen, Debug, "SEH __except handler begin at offset ", handler.handler_offset,
				  " is_constant=", handler.is_constant_filter,
				  " constant_value=", handler.constant_filter_value,
				  " filter_result=", handler.filter_result,
				  " filter_funclet=", handler.filter_funclet_offset);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleSehExceptEnd([[maybe_unused]] const IrInstruction& instruction) {
		// SehExceptEnd marks the end of a __except handler
		// Pop this try block from the stack

	FLASH_LOG(Codegen, Debug, "SEH __except handler end at offset ",
			  static_cast<uint32_t>(textSectionData.size()) - current_function_offset_);

	if (!seh_try_block_stack_.empty()) {
		seh_try_block_stack_.pop_back();
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleSehFinallyCall(const IrInstruction& instruction) {
		// SehFinallyCall: normal-flow call to the __finally funclet
		// Emits: xor ecx,ecx; mov rdx,rbp; call funclet_label; jmp end_label
		// ECX=0 means "normal termination" (AbnormalTermination() returns false)
		// RDX=frame pointer (establisher frame for the funclet)

	const auto& op = instruction.getTypedPayload<SehFinallyCallOp>();

	FLASH_LOG(Codegen, Debug, "SEH __finally call: funclet=", op.funclet_label, " end=", op.end_label);

		// Flush all dirty registers before the call
	flushAllDirtyRegisters();

		// xor ecx, ecx (AbnormalTermination = false)
		// Use 32-bit XOR (no REX.W) since we only need ECX zeroed
	textSectionData.push_back(0x31); // XOR r/m32, r32
	textSectionData.push_back(0xC9); // ModR/M: ECX, ECX

		// Establisher frame: RSP for realigned (FrameReg=0) frames, else RBP.
	if (current_function_realigns_rbp_) {
		emitMovRegReg(X64Register::RDX, X64Register::RSP);
	} else {
		emitMovRegReg(X64Register::RDX, X64Register::RBP);
	}

		// call funclet_label (CALL rel32 - patched later)
	textSectionData.push_back(0xE8);
	uint32_t call_patch = static_cast<uint32_t>(textSectionData.size());
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	pending_branches_.push_back({StringTable::getOrInternStringHandle(op.funclet_label), call_patch});

		// jmp end_label (JMP rel32 - patched later)
	textSectionData.push_back(0xE9);
	uint32_t jmp_patch = static_cast<uint32_t>(textSectionData.size());
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	textSectionData.push_back(0x00);
	pending_branches_.push_back({StringTable::getOrInternStringHandle(op.end_label), jmp_patch});
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleSehFinallyBegin([[maybe_unused]] const IrInstruction& instruction) {
		// SehFinallyBegin marks the start of a __finally funclet
		// This is both the normal-flow entry and the unwind-phase entry.
		// __C_specific_handler calls it with: ECX=AbnormalTermination, RDX=EstablisherFrame
		// Normal flow calls it with: ECX=0, RDX=RBP

		// Record handler offset in the current SEH try block
	if (!seh_try_block_stack_.empty()) {
		auto& block = current_function_seh_try_blocks_[seh_try_block_stack_.back()];
		SehFinallyHandler handler;
		handler.handler_offset = static_cast<uint32_t>(textSectionData.size()) - current_function_offset_;

		block.finally_handler = handler;

		FLASH_LOG(Codegen, Debug, "SEH __finally funclet begin at offset ", handler.handler_offset);
	}

		// Emit funclet prologue:
		//   push rbp
		//   sub rsp, 32     (shadow space for any calls within __finally)
		//   Rebuild parent frame from EstablisherFrame (RDX): lea+optional realign policy.
		//   mov [rsp+8], ecx  (save AbnormalTermination flag for _abnormal_termination() intrinsic)
	emitPushReg(X64Register::RBP);
	emitSubRSP(32);
	if (current_function_realigns_rbp_) {
		emitFuncletLeaRbpFromRdx(seh_funclet_lea_rbp_patches_);
	} else {
		emitMovRegReg(X64Register::RBP, X64Register::RDX);
	}

		// Save AbnormalTermination (ECX) to shadow space slot 2 ([rsp+0x08])
		// _abnormal_termination() will load it from there.
		// mov dword ptr [rsp+8], ecx  (89 4C 24 08)
	textSectionData.push_back(static_cast<char>(0x89));
	textSectionData.push_back(static_cast<char>(0x4C));
	textSectionData.push_back(0x24);
	textSectionData.push_back(0x08);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleSehFinallyEnd([[maybe_unused]] const IrInstruction& instruction) {
		// SehFinallyEnd marks the end of a __finally funclet
		// Emit funclet epilogue + ret

	FLASH_LOG(Codegen, Debug, "SEH __finally funclet end at offset ",
			  static_cast<uint32_t>(textSectionData.size()) - current_function_offset_);

		// Flush all dirty registers before returning
	flushAllDirtyRegisters();

		// Emit funclet epilogue:
		//   add rsp, 32
		//   pop rbp
		//   ret
	emitAddRSP(32);
	emitPopReg(X64Register::RBP);
	textSectionData.push_back(0xC3); // RET
	funclet_keeps_unaligned_rbp_ = false;

		// Pop this try block from the stack
	if (!seh_try_block_stack_.empty()) {
		seh_try_block_stack_.pop_back();
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleSehFilterBegin([[maybe_unused]] const IrInstruction& instruction) {
		// SehFilterBegin marks the start of a filter funclet
		// __C_specific_handler calls it with: RCX=EXCEPTION_POINTERS*, RDX=EstablisherFrame
		// The filter must return the filter result in EAX

		// Record filter funclet offset
	current_seh_filter_funclet_offset_ = static_cast<uint32_t>(textSectionData.size()) - current_function_offset_;

	FLASH_LOG(Codegen, Debug, "SEH filter funclet begin at offset ", current_seh_filter_funclet_offset_);

		// Emit funclet prologue:
		//   push rbp
		//   sub rsp, 32     (shadow space)
		//   Rebuild parent frame from EstablisherFrame (RDX).
	emitPushReg(X64Register::RBP);
	emitSubRSP(32);
	if (current_function_realigns_rbp_) {
		emitFuncletLeaRbpFromRdx(seh_funclet_lea_rbp_patches_);
	} else {
		emitMovRegReg(X64Register::RBP, X64Register::RDX);
	}

		// Save EXCEPTION_POINTERS* (RCX) to shadow space slot 2 ([rsp+0x08])
		// so GetExceptionCode() / GetExceptionInformation() can load it after RCX may be clobbered.
		// mov qword ptr [rsp+8], rcx  (48 89 4C 24 08)
	textSectionData.push_back(0x48);
	textSectionData.push_back(static_cast<char>(0x89));
	textSectionData.push_back(static_cast<char>(0x4C));
	textSectionData.push_back(0x24);
	textSectionData.push_back(0x08);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleSehGetExceptionCode(const IrInstruction& instruction) {
		// SehGetExceptionCode: GetExceptionCode() intrinsic in filter funclet
		// EXCEPTION_POINTERS* was saved to [rsp+0x08] in handleSehFilterBegin
		// EXCEPTION_POINTERS->ExceptionRecord = [RCX+0] (pointer to EXCEPTION_RECORD)
		// EXCEPTION_RECORD->ExceptionCode     = [ExceptionRecord+0] (DWORD at offset 0)
	const auto& op = instruction.getTypedPayload<SehExceptionIntrinsicOp>();

		// mov rax, [rsp+0x08]   ; EXCEPTION_POINTERS* (48 8B 44 24 08)
	textSectionData.push_back(0x48);
	textSectionData.push_back(static_cast<char>(0x8B));
	textSectionData.push_back(0x44);
	textSectionData.push_back(0x24);
	textSectionData.push_back(0x08);
		// mov rax, [rax]        ; ExceptionRecord* (48 8B 00)
	textSectionData.push_back(0x48);
	textSectionData.push_back(static_cast<char>(0x8B));
	textSectionData.push_back(0x00);
		// mov eax, [rax]        ; ExceptionCode (DWORD) (8B 00)
	textSectionData.push_back(static_cast<char>(0x8B));
	textSectionData.push_back(0x00);

		// Store 32-bit result to the result temp var (accessible via parent's RBP)
	int32_t result_offset = getStackOffsetFromTempVar(op.result, 32);
	emitMovToFrameBySize(X64Register::RAX, result_offset, 32);

	FLASH_LOG(Codegen, Debug, "SehGetExceptionCode: result temp at [rbp+", result_offset, "]");
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleSehGetExceptionInfo(const IrInstruction& instruction) {
		// SehGetExceptionInfo: GetExceptionInformation() intrinsic in filter funclet
		// Returns the EXCEPTION_POINTERS* that was saved to [rsp+0x08] in handleSehFilterBegin
	const auto& op = instruction.getTypedPayload<SehExceptionIntrinsicOp>();

		// mov rax, [rsp+0x08]   ; EXCEPTION_POINTERS* (48 8B 44 24 08)
	textSectionData.push_back(0x48);
	textSectionData.push_back(static_cast<char>(0x8B));
	textSectionData.push_back(0x44);
	textSectionData.push_back(0x24);
	textSectionData.push_back(0x08);

		// Store 64-bit pointer to the result temp var (accessible via parent's RBP)
	int32_t result_offset = getStackOffsetFromTempVar(op.result, 64);
	emitMovToFrameBySize(X64Register::RAX, result_offset, 64);

	FLASH_LOG(Codegen, Debug, "SehGetExceptionInfo: result temp at [rbp+", result_offset, "]");
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleSehFilterEnd(const IrInstruction& instruction) {
		// SehFilterEnd marks the end of a filter funclet
		// Move filter result to EAX and return

	const auto& op = instruction.getTypedPayload<SehFilterEndOp>();

	FLASH_LOG(Codegen, Debug, "SEH filter funclet end, result temp=", op.filter_result.var_number,
			  " is_constant=", op.is_constant_result);

		// Flush all dirty registers to ensure filter result is on the stack
	flushAllDirtyRegisters();

		// Load the filter result into EAX
	if (op.is_constant_result) {
			// Constant filter result (e.g. from a comma expression ending in a literal)
			// mov eax, imm32
		emitMovImm32(X64Register::RAX, static_cast<uint32_t>(op.constant_result));
	} else {
			// Load the filter result from its stack slot via RBP-relative addressing
		int32_t filter_offset = getStackOffsetFromTempVar(op.filter_result, 32);
		emitMovFromFrameBySize(X64Register::RAX, filter_offset, 32);
	}

		// Emit funclet epilogue:
		//   add rsp, 32
		//   pop rbp
		//   ret
	emitAddRSP(32);
	emitPopReg(X64Register::RBP);
	textSectionData.push_back(0xC3); // RET
	funclet_keeps_unaligned_rbp_ = false;
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleSehSaveExceptionCode(const IrInstruction& instruction) {
		// SehSaveExceptionCode: called at start of filter funclet.
		// EXCEPTION_POINTERS* was saved to [rsp+0x08] in handleSehFilterBegin.
		// This handler reads ExceptionCode and writes it to a parent-frame slot so
		// GetExceptionCode() works in the __except body (not just the filter expression).
	const auto& op = instruction.getTypedPayload<SehSaveExceptionCodeOp>();

		// mov rax, [rsp+0x08]   ; EXCEPTION_POINTERS* (48 8B 44 24 08)
	textSectionData.push_back(0x48);
	textSectionData.push_back(static_cast<char>(0x8B));
	textSectionData.push_back(0x44);
	textSectionData.push_back(0x24);
	textSectionData.push_back(0x08);
		// mov rax, [rax]        ; ExceptionRecord* (48 8B 00)
	textSectionData.push_back(0x48);
	textSectionData.push_back(static_cast<char>(0x8B));
	textSectionData.push_back(0x00);
		// mov eax, [rax]        ; ExceptionCode (DWORD) (8B 00)
	textSectionData.push_back(static_cast<char>(0x8B));
	textSectionData.push_back(0x00);

		// Store 32-bit ExceptionCode to the parent-frame slot (accessible via RBP)
	int32_t saved_offset = getStackOffsetFromTempVar(op.saved_var, 32);
	emitMovToFrameBySize(X64Register::RAX, saved_offset, 32);

	FLASH_LOG(Codegen, Debug, "SehSaveExceptionCode: saved to [rbp+", saved_offset, "]");
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleSehGetExceptionCodeBody(const IrInstruction& instruction) {
		// SehGetExceptionCodeBody: load ExceptionCode from parent-frame slot
		// (the slot was written by handleSehSaveExceptionCode in the filter funclet)
	const auto& op = instruction.getTypedPayload<SehGetExceptionCodeBodyOp>();

		// Load saved ExceptionCode from parent-frame slot
	int32_t saved_offset = getStackOffsetFromTempVar(op.saved_var, 32);
	emitMovFromFrameBySize(X64Register::RAX, saved_offset, 32);

		// Store to result slot
	int32_t result_offset = getStackOffsetFromTempVar(op.result, 32);
	emitMovToFrameBySize(X64Register::RAX, result_offset, 32);

	FLASH_LOG(Codegen, Debug, "SehGetExceptionCodeBody: from [rbp+", saved_offset, "] -> result [rbp+", result_offset, "]");
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleSehAbnormalTermination(const IrInstruction& instruction) {
		// SehAbnormalTermination: _abnormal_termination() / AbnormalTermination() intrinsic
		// Only valid inside a __finally funclet.
		// ECX was saved to [rsp+0x08] in handleSehFinallyBegin.
		// Returns: 0 if __finally running due to normal control flow,
		//          non-zero if __finally running during exception unwind.
	const auto& op = instruction.getTypedPayload<SehAbnormalTerminationOp>();

		// mov eax, [rsp+0x08]   ; AbnormalTermination flag (8B 44 24 08)
	textSectionData.push_back(static_cast<char>(0x8B));
	textSectionData.push_back(0x44);
	textSectionData.push_back(0x24);
	textSectionData.push_back(0x08);

		// Store 32-bit result to result slot
	int32_t result_offset = getStackOffsetFromTempVar(op.result, 32);
	emitMovToFrameBySize(X64Register::RAX, result_offset, 32);

	FLASH_LOG(Codegen, Debug, "SehAbnormalTermination: result at [rbp+", result_offset, "]");
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::handleSehLeave(const IrInstruction& instruction) {
		// SehLeave implements the __leave statement
		// This should jump to the end of the current __try block (or __finally if present)

	const auto& leave_op = instruction.getTypedPayload<SehLeaveOp>();
	std::string_view target_label = leave_op.target_label;

	FLASH_LOG(Codegen, Debug, "SEH __leave statement at offset ",
			  static_cast<uint32_t>(textSectionData.size()) - current_function_offset_,
			  " target=", target_label);

		// Flush all dirty registers before jumping
	flushAllDirtyRegisters();

			// Generate JMP instruction (E9 + 32-bit relative offset)
			// We'll use a placeholder offset and fix it up later
	emitJmpToLabel(StringTable::getOrInternStringHandle(target_label));
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::finalizeSections() {
		// Emit global variables to .data/.rodata/.bss sections FIRST
		// This creates the symbols that relocations will reference
	for (const auto& global : global_variables_) {
		if (global.is_extern_only) {
			continue;
		}
		const bool has_absolute_relocation = global.reloc_target.isValid() || !global.data_relocations.empty();
		writer.add_global_variable_data(StringTable::getStringView(global.name), global.size_in_bytes, global.is_initialized, global.init_data, global.is_rodata,
										global.is_selectany, has_absolute_relocation);
	}

		// Emit data section relocations for pointer/reference globals initialized with &symbol
	for (const auto& global : global_variables_) {
		if (global.reloc_target.isValid()) {
			writer.add_data_relocation(StringTable::getStringView(global.name), StringTable::getStringView(global.reloc_target), 0, global.reloc_addend);
		}
		for (const DataRelocation& element : global.data_relocations) {
			writer.add_data_relocation(StringTable::getStringView(global.name), StringTable::getStringView(element.target), element.offset_in_symbol, element.addend);
		}
	}

	if constexpr (std::is_same_v<TWriterClass, ObjectFileWriter>) {
		FlashCpp::FlatHashSet<StringHandle, StringHandleHash, std::equal_to<>, 8> emitted_thunks;
		for (const auto& thunk : this_adjusting_thunks_) {
			if (emitted_thunks.insert(thunk.symbol)) {
				writer.emitThisAdjustingThunk(thunk.symbol.view(), thunk.target.view(), thunk.offset, thunk.this_register);
			}
		}
	}

		// Emit vtables to .rdata section
	for (const auto& vtable : vtables_) {
			// Convert vector<string> to vector<string_view> for passing as span
		std::vector<std::string_view> func_symbols_sv;
		func_symbols_sv.reserve(vtable.function_symbols.size());
		for (const auto& sym : vtable.function_symbols) {
			func_symbols_sv.push_back(sym);
		}

		std::vector<std::string_view> base_class_names_sv;
		base_class_names_sv.reserve(vtable.base_class_names.size());
		for (const auto& name : vtable.base_class_names) {
			base_class_names_sv.push_back(name);
		}

		writer.add_vtable(StringTable::getStringView(vtable.vtable_symbol), func_symbols_sv, StringTable::getStringView(vtable.class_name),
						  base_class_names_sv, vtable.base_class_info, vtable.virtual_base_offsets,
						  vtable.rtti_info, vtable.subobject_type_index, vtable.offset_to_top);
	}

		// Patch all pending branches before finalizing
	finalizeFunctionBranches();

		// Finalize the last function (if any) since there's no subsequent handleFunctionDecl to trigger it
	if (current_function_name_.isValid()) {
			// Calculate actual stack space needed from scope_stack_space (which includes varargs area if present)
			// scope_stack_space is negative (offset from RBP), so negate to get positive size
		size_t total_stack = static_cast<size_t>(-variable_scopes.back().scope_stack_space);

			// Ensure stack frame also covers any catch object slot used by FH3 materialization.
		for (const auto& try_block : current_function_try_blocks_) {
			for (const auto& handler : try_block.catch_handlers) {
				if (handler.catch_obj_stack_offset < 0) {
					size_t required_stack = static_cast<size_t>(-handler.catch_obj_stack_offset);
					if (required_stack > total_stack) {
						total_stack = required_stack;
					}
				}
			}
		}

			// For C++ EH functions with the establisher-frame model (FrameOffset>0),
			// ensure 32 bytes of shadow/home space at the bottom of the frame.
		if (current_function_has_cpp_eh_) {
			size_t vars_used = static_cast<size_t>(-variable_scopes.back().scope_stack_space);
			if (total_stack < vars_used + 32) {
				total_stack = vars_used + 32;
			}
		}

			// Stack alignment: After PUSH RBP, RSP is 16-aligned.
			// SUB RSP, N must keep it 16-aligned for subsequent CALLs.
			// Both Linux and Windows: Align total_stack to 16n (multiple of 16)
		if (total_stack % 16 != 0) {
			total_stack = (total_stack + 15) & ~15;	// Round up to next 16n
		}

		checkedStackFrameSize(total_stack);
		patchWindowsStackProbe(static_cast<uint32_t>(total_stack));

		emitWindowsCleanupFuncletsAndPopulateUnwindMap();

				// Windows EH (MSVC ABI): the establisher-frame size is capped at 15*16=240 bytes
				// (maximum SET_FPREG offset encodable in unwind codes).  Anything above that goes
				// into a second SUB RSP patched via eh_prologue_extra_sub_rsp_offset_.
				// ELF (SysV ABI): no such cap — the traditional push/mov-rbp/sub-rsp prologue
				// accommodates any frame size in the single SUB RSP, so always use total_stack.
		uint32_t eh_effective_frame_size;
		uint32_t eh_extra_stack_size;
		if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			eh_effective_frame_size = static_cast<uint32_t>(total_stack);
			eh_extra_stack_size = 0;
		} else {
			const bool split_eh_frame = current_function_has_cpp_eh_ && !current_function_realigns_rbp_;
			eh_effective_frame_size = split_eh_frame
										  ? static_cast<uint32_t>(std::min<uint32_t>(static_cast<uint32_t>(total_stack / 16), 15u) * 16)
										  : static_cast<uint32_t>(total_stack);
			eh_extra_stack_size = split_eh_frame ? static_cast<uint32_t>(total_stack) - eh_effective_frame_size : 0;
		}

				// Patch the main prologue SUB RSP immediate.
		if (current_function_prologue_offset_ > 0) {
			uint32_t patch_offset = current_function_prologue_offset_ + 3;
			uint32_t prologue_stack = (current_function_has_cpp_eh_ && !current_function_realigns_rbp_)
										 ? eh_effective_frame_size
										 : static_cast<uint32_t>(total_stack);
			const auto bytes = std::bit_cast<std::array<uint8_t, 4>>(prologue_stack);
			for (int i = 0; i < 4; i++) {
				textSectionData[patch_offset + i] = bytes[i];
			}
		}

				// Patch the optional post-frame SUB RSP in the EH prologue.
		if (eh_prologue_extra_sub_rsp_offset_ > 0) {
			if (eh_extra_stack_size > 0) {
				uint32_t patch_offset = eh_prologue_extra_sub_rsp_offset_ + 3;
				const auto bytes = std::bit_cast<std::array<uint8_t, 4>>(eh_extra_stack_size);
				for (int i = 0; i < 4; i++) {
					textSectionData[patch_offset + i] = bytes[i];
				}
			} else {
				static constexpr std::array<uint8_t, 7> kSevenByteNop = {0x0F, 0x1F, 0x80, 0x00, 0x00, 0x00, 0x00};
				for (size_t i = 0; i < kSevenByteNop.size(); ++i) {
					textSectionData[eh_prologue_extra_sub_rsp_offset_ + i] = kSevenByteNop[i];
				}
			}
		}

		patchCatchContinuationExtraStackToNop();

		for (auto fixup_patch_offset : catch_continuation_lea_rbp_patches_) {
			const auto bytes = std::bit_cast<std::array<char, 4>>(static_cast<uint32_t>(total_stack));
			for (int i = 0; i < 4; i++) {
				textSectionData[fixup_patch_offset + i] = bytes[i];
			}
		}
		catch_continuation_lea_rbp_patches_.clear();

		if (eh_prologue_lea_rbp_offset_ > 0) {
			uint32_t lea_patch_offset = eh_prologue_lea_rbp_offset_ + 4;
			const auto bytes = std::bit_cast<std::array<char, 4>>(eh_effective_frame_size);
			for (int i = 0; i < 4; i++) {
				textSectionData[lea_patch_offset + i] = bytes[i];
			}
		}

		uint32_t funclet_parent_rbp_disp = eh_effective_frame_size;
		for (auto funclet_lea_offset : catch_funclet_lea_rbp_patches_) {
			uint32_t lea_patch_offset = funclet_lea_offset + 3;
			const auto bytes = std::bit_cast<std::array<char, 4>>(funclet_parent_rbp_disp);
			for (int i = 0; i < 4; i++) {
				textSectionData[lea_patch_offset + i] = bytes[i];
			}
		}
		catch_funclet_lea_rbp_patches_.clear();

		for (auto funclet_lea_offset : cleanup_funclet_lea_rbp_patches_) {
			uint32_t lea_patch_offset = funclet_lea_offset + 3;
			const auto bytes = std::bit_cast<std::array<char, 4>>(funclet_parent_rbp_disp);
			for (int i = 0; i < 4; i++) {
				textSectionData[lea_patch_offset + i] = bytes[i];
			}
		}
		cleanup_funclet_lea_rbp_patches_.clear();

		for (auto funclet_lea_offset : seh_funclet_lea_rbp_patches_) {
			uint32_t lea_patch_offset = funclet_lea_offset + 3;
			const auto bytes = std::bit_cast<std::array<char, 4>>(static_cast<uint32_t>(total_stack));
			for (int i = 0; i < 4; i++) {
				textSectionData[lea_patch_offset + i] = bytes[i];
			}
		}
		seh_funclet_lea_rbp_patches_.clear();

		for (uint32_t lea_disp_offset : canonical_frame_top_lea_patches_) {
			const auto bytes = std::bit_cast<std::array<char, 4>>(static_cast<uint32_t>(total_stack));
			for (int i = 0; i < 4; i++) {
				textSectionData[lea_disp_offset + i] = bytes[i];
			}
		}
		canonical_frame_top_lea_patches_.clear();

		for (uint32_t add_rsp_offset : realign_epilogue_add_rsp_patches_) {
			const auto bytes = std::bit_cast<std::array<uint8_t, 4>>(static_cast<uint32_t>(total_stack));
			for (int i = 0; i < 4; i++) {
				textSectionData[add_rsp_offset + 3 + i] = bytes[i];
			}
		}
		realign_epilogue_add_rsp_patches_.clear();

			// noexcept enforcement: inject terminate LP if needed (ELF only)
		injectNoexceptTerminateLPIfNeeded();

		uint32_t function_length = static_cast<uint32_t>(textSectionData.size()) - current_function_offset_;

			// Update function length
		writer.update_function_length(StringTable::getStringView(current_function_mangled_name_), function_length);

		emitCurrentFunctionUnwind(function_length, static_cast<uint32_t>(total_stack));

			// Clear the current function state
		current_function_name_ = StringHandle();
		current_function_offset_ = 0;
		current_catch_handler_ = nullptr;
		current_catch_handler_ref_ = ActiveCatchHandlerRef{};
		catch_codegen_context_stack_.clear();
		in_catch_funclet_ = false;
		catch_funclet_return_slot_offset_ = 0;
		catch_funclet_return_flag_slot_offset_ = 0;
		catch_funclet_return_label_counter_ = 0;
		catch_has_pending_parent_return_ = false;
		current_catch_continuation_label_ = StringHandle();
		catch_return_bridges_.clear();
	}

		// Unique-function global relocs stay pending until symbols exist. Vague-linkage
		// functions already consumed theirs at native COMDAT emission so later functions
		// cannot steal the same unified offsets.
	for (const auto& reloc : pending_global_relocations_) {
		writer.add_text_relocation(reloc.offset, std::string(StringTable::getStringView(reloc.symbol_name)), reloc.type, reloc.addend);
	}
	pending_global_relocations_.clear();

	emitWindowsStackProbeHelper();

	writer.add_data(textSectionData, SectionType::TEXT);
	if constexpr (std::is_same_v<TWriterClass, ObjectFileWriter>) {
		writer.emitInlineFunctionComdats(textSectionData);
	}

		// Finalize debug information
	writer.finalize_debug_info();
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emit_dynamic_cast_runtime_helpers() {
		// Emit both __dynamic_cast_check and __dynamic_cast_throw_bad_cast functions
		// These are auto-generated as native x64 machine code
	emit_dynamic_cast_check_function();
	emit_dynamic_cast_throw_function();
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emit_dynamic_cast_check_function() {
		// Record function start
	uint32_t function_offset = static_cast<uint32_t>(textSectionData.size());

	if constexpr (std::is_same_v<TWriterClass, ElfFileWriter>) {
			// ========== Linux/ELF: Itanium C++ ABI type_info implementation ==========
			// Parameters: RDI = source type_info, RSI = target type_info
			// Returns: AL = 1 if cast valid, 0 otherwise

			// Simple implementation for Itanium ABI:
			// - Check if source == target (pointer equality)
			// - For SI/VMI classes, check base class (at offset 16 for SIClassTypeInfo)

			// Function prologue - save non-volatile registers (RBX for base pointer check)
		emitPushReg(X64Register::RBX);

			// Null check: if (!source || !target) return false
		emitTestRegReg(X64Register::RDI);  // TEST RDI, RDI
		size_t null_source_jmp = textSectionData.size();
		textSectionData.push_back(0x74);	 // JZ rel8
		textSectionData.push_back(0x00);	 // Placeholder

		emitTestRegReg(X64Register::RSI);  // TEST RSI, RSI
		size_t null_target_jmp = textSectionData.size();
		textSectionData.push_back(0x74);	 // JZ rel8
		textSectionData.push_back(0x00);	 // Placeholder

			// Pointer equality: if (source == target) return true
		emitCmpRegReg(X64Register::RDI, X64Register::RSI);  // CMP RDI, RSI
		size_t eq_check_jmp = textSectionData.size();
		textSectionData.push_back(0x74);	 // JE rel8
		textSectionData.push_back(0x00);	 // Placeholder

			// Check if source has base class (ItaniumSIClassTypeInfo has base at offset 16)
			// Load potential base class pointer from source+16 into RBX
		emitMovRegFromMemRegDisp8(X64Register::RBX, X64Register::RDI, 16);  // MOV RBX, [RDI+16]

			// Check if base pointer is null
		emitTestRegReg(X64Register::RBX);  // TEST RBX, RBX
		size_t no_base_jmp = textSectionData.size();
		textSectionData.push_back(0x74);	 // JZ rel8
		textSectionData.push_back(0x00);	 // Placeholder

			// Compare base with target: if (base == target) return true
		emitCmpRegReg(X64Register::RBX, X64Register::RSI);  // CMP RBX, RSI
		size_t base_eq_jmp = textSectionData.size();
		textSectionData.push_back(0x74);	 // JE rel8
		textSectionData.push_back(0x00);	 // Placeholder

			// return_false:
		size_t return_false = textSectionData.size();
		emitXorRegReg(X64Register::RAX);	 // XOR RAX, RAX (AL = 0)
		emitPopReg(X64Register::RBX);
		emitRet();

			// return_true:
		size_t return_true = textSectionData.size();
		emitMovRegImm8(X64Register::RAX, 1);	 // MOV AL, 1
		emitPopReg(X64Register::RBX);
		emitRet();

			// Patch jump offsets
		textSectionData[null_source_jmp + 1] = static_cast<uint8_t>(return_false - null_source_jmp - 2);
		textSectionData[null_target_jmp + 1] = static_cast<uint8_t>(return_false - null_target_jmp - 2);
		textSectionData[eq_check_jmp + 1] = static_cast<uint8_t>(return_true - eq_check_jmp - 2);
		textSectionData[no_base_jmp + 1] = static_cast<uint8_t>(return_false - no_base_jmp - 2);
		textSectionData[base_eq_jmp + 1] = static_cast<uint8_t>(return_true - base_eq_jmp - 2);

	} else {
			// ========== Windows/COFF: MSVC RTTI Complete Object Locator implementation ==========
			// Parameters: RCX = source_col, RDX = target_col
			// Returns: AL = 1 if cast valid, 0 otherwise

			// Function prologue - save non-volatile registers
		emitPushReg(X64Register::RBX);  // Save RBX
		emitPushReg(X64Register::RSI);  // Save RSI (will use for loop counter)
		emitPushReg(X64Register::RDI);  // Save RDI (will use for base pointer)
		emitSubRSP(32);	// Shadow space for recursive calls

		// Null check: if (!source_col || !target_col) return false
		emitTestRegReg(X64Register::RCX);  // TEST RCX, RCX
		emitJumpIfZero(5);  // JZ to next null check

		emitTestRegReg(X64Register::RDX);  // TEST RDX, RDX
		size_t null_check_to_false = textSectionData.size();
		emitJumpIfZero(0);  // JZ -> return_false (will patch offset)

		// COL pointer equality check: if (source_col == target_col) return true
		emitCmpRegReg(X64Register::RCX, X64Register::RDX);  // CMP RCX, RDX
		size_t ptr_eq_to_true = textSectionData.size();
		emitJumpIfEqual(0);	// JE -> return_true (will patch offset)

		// Get type descriptors from COLs
		// source_type_desc = source_col->type_descriptor (at offset 12)
		// target_type_desc = target_col->type_descriptor (at offset 12)
		emitMovRegFromMemRegDisp8(X64Register::R8, X64Register::RCX, 12);	  // MOV R8, [RCX+12] (source type_desc)
		emitMovRegFromMemRegDisp8(X64Register::R9, X64Register::RDX, 12);	  // MOV R9, [RDX+12] (target type_desc)

		// Type descriptor pointer equality: if (source_type_desc == target_type_desc) return true
		emitCmpRegReg(X64Register::R8, X64Register::R9);	 // CMP R8, R9
		size_t type_desc_eq_to_true = textSectionData.size();
		emitJumpIfEqual(0);	// JE -> return_true (will patch offset)

		// Get class hierarchy from source COL
		// source_hierarchy = source_col->hierarchy (at offset 20)
		emitMovRegFromMemRegDisp8(X64Register::R10, X64Register::RCX, 20);  // MOV R10, [RCX+20] (source hierarchy)

		// Null check on hierarchy
		emitTestRegReg(X64Register::R10);  // TEST R10, R10
		size_t null_hierarchy_to_false = textSectionData.size();
		emitJumpIfZero(0);  // JZ -> return_false (will patch offset)

		// Get num_base_classes from hierarchy (at offset 8)
		emitMovRegFromMemRegDisp8(X64Register::RBX, X64Register::R10, 8);  // MOV RBX, [R10+8] (num_base_classes)

		// Validate num_bases <= 64 (buffer overflow protection)
		emitCmpRegImm32(X64Register::RBX, 64);  // CMP RBX, 64
		size_t overflow_to_false = textSectionData.size();
		emitJumpIfAbove(0);	// JA -> return_false (will patch offset)

		// Check if num_bases == 0 (no base classes, should not happen but check anyway)
		emitTestRegReg(X64Register::RBX);  // TEST RBX, RBX
		size_t no_bases_to_false = textSectionData.size();
		emitJumpIfZero(0);  // JZ -> return_false (will patch offset)

		// Get base class array from hierarchy (at offset 12)
		emitMovRegFromMemRegDisp8(X64Register::R11, X64Register::R10, 12);  // MOV R11, [R10+12] (base_class_array)

		// Null check on base class array
		emitTestRegReg(X64Register::R11);  // TEST R11, R11
		size_t null_bca_to_false = textSectionData.size();
		emitJumpIfZero(0);  // JZ -> return_false (will patch offset)

		// Initialize loop counter: RSI = 0
		emitXorRegReg(X64Register::RSI);	 // XOR RSI, RSI (RSI = 0)

		// loop_start: iterate through base class descriptors
		size_t loop_start = textSectionData.size();

		// Get base_class_descriptor pointer: [R11 + RSI*8]
		emitLeaRegScaledIndex(X64Register::RDI, X64Register::R11, X64Register::RSI, 8, 0);
		emitMovRegFromMemRegSized(X64Register::RDI, X64Register::RDI, 64);  // MOV RDI, [RDI] (load BCD pointer)

		// Null check on BCD
		emitTestRegReg(X64Register::RDI);  // TEST RDI, RDI
		size_t null_bcd_skip = textSectionData.size();
		emitJumpIfZero(0);  // JZ -> loop_continue (will patch offset to skip this iteration)

		// Get type descriptor from BCD (at offset 0)
		emitMovRegFromMemRegSized(X64Register::RAX, X64Register::RDI, 64);  // MOV RAX, [RDI] (base type_desc)

		// Compare with target type descriptor: if (base_type_desc == target_type_desc) return true
		emitCmpRegReg(X64Register::RAX, X64Register::R9);  // CMP RAX, R9 (target type_desc)
		size_t base_match_to_true = textSectionData.size();
		emitJumpIfEqual(0);	// JE -> return_true (will patch offset)

		// loop_continue:
		size_t loop_continue = textSectionData.size();

		// Patch null BCD skip jump
		int8_t skip_offset = static_cast<int8_t>(loop_continue - null_bcd_skip - 2);
		textSectionData[null_bcd_skip + 1] = static_cast<uint8_t>(skip_offset);

		// Increment loop counter and check
		emitIncReg(X64Register::RSI);  // INC RSI
		emitCmpRegReg(X64Register::RSI, X64Register::RBX);  // CMP RSI, RBX (counter vs num_bases)

		// JB loop_start (jump if below)
		int32_t loop_offset = static_cast<int32_t>(loop_start) - static_cast<int32_t>(textSectionData.size()) - 2;
		if (loop_offset < -128 || loop_offset > 127) {
			// Offset too large for int8, use two-step jump
			// 126 is the max safe value that fits in int8 range and allows for a subsequent longer jump
			// This fallback should not occur in practice with normal RTTI structures
			constexpr int8_t MAX_SHORT_JUMP = 126;
			emitJumpIfBelow(MAX_SHORT_JUMP);
		} else {
			emitJumpIfBelow(static_cast<int8_t>(loop_offset));
		}

		// return_false:
		size_t return_false = textSectionData.size();
		emitXorRegReg(X64Register::RAX);	 // XOR RAX, RAX (AL = 0)
		emitAddRSP(32);	// Remove shadow space
		emitPopReg(X64Register::RDI);
		emitPopReg(X64Register::RSI);
		emitPopReg(X64Register::RBX);
		emitRet();

		// return_true:
		size_t return_true = textSectionData.size();
		emitMovRegImm8(X64Register::RAX, 1);	 // MOV AL, 1
		emitAddRSP(32);	// Remove shadow space
		emitPopReg(X64Register::RDI);
		emitPopReg(X64Register::RSI);
		emitPopReg(X64Register::RBX);
		emitRet();

		// Patch jump offsets
		int8_t offset_to_false = static_cast<int8_t>(return_false - null_check_to_false - 2);
		textSectionData[null_check_to_false + 1] = static_cast<uint8_t>(offset_to_false);

		offset_to_false = static_cast<int8_t>(return_false - null_hierarchy_to_false - 2);
		textSectionData[null_hierarchy_to_false + 1] = static_cast<uint8_t>(offset_to_false);

		offset_to_false = static_cast<int8_t>(return_false - overflow_to_false - 2);
		textSectionData[overflow_to_false + 1] = static_cast<uint8_t>(offset_to_false);

		offset_to_false = static_cast<int8_t>(return_false - no_bases_to_false - 2);
		textSectionData[no_bases_to_false + 1] = static_cast<uint8_t>(offset_to_false);

		offset_to_false = static_cast<int8_t>(return_false - null_bca_to_false - 2);
		textSectionData[null_bca_to_false + 1] = static_cast<uint8_t>(offset_to_false);

		int8_t offset_to_true = static_cast<int8_t>(return_true - ptr_eq_to_true - 2);
		textSectionData[ptr_eq_to_true + 1] = static_cast<uint8_t>(offset_to_true);

		offset_to_true = static_cast<int8_t>(return_true - type_desc_eq_to_true - 2);
		textSectionData[type_desc_eq_to_true + 1] = static_cast<uint8_t>(offset_to_true);

		offset_to_true = static_cast<int8_t>(return_true - base_match_to_true - 2);
		textSectionData[base_match_to_true + 1] = static_cast<uint8_t>(offset_to_true);

	}  // end Windows/COFF implementation

		// Calculate function length
	uint32_t function_length = static_cast<uint32_t>(textSectionData.size()) - function_offset;

		// Add function symbol (extern "C" linkage - no name mangling)
	writer.add_function_symbol("__dynamic_cast_check", function_offset, 0, Linkage::C, /* is_inline */ false);
	writer.update_function_length("__dynamic_cast_check", function_length);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::emit_dynamic_cast_throw_function() {
		// Record function start
	uint32_t function_offset = static_cast<uint32_t>(textSectionData.size());

		// Proper C++ exception throwing via MSVC runtime
		// Call _CxxThrowException with bad_cast exception object

		// For a complete implementation with C++ exception support:
		// 1. We would allocate a std::bad_cast object
		// 2. Call _CxxThrowException(exception_object, throw_info)
		// 3. Link with C++ runtime libraries

		// Current implementation: Call a stub that triggers std::terminate
		// This ensures the program doesn't continue with invalid state

		// For MSVC compatibility, we'd do:
		// SUB RSP, 40  (shadow space + alignment)
	emitSubRSP(40);

		// XOR ECX, ECX  (nullptr for exception object - will call terminate)
	emitXorRegReg(X64Register::RCX);

		// XOR EDX, EDX  (nullptr for throw info - will call terminate)
	emitXorRegReg(X64Register::RDX);

		// CALL _CxxThrowException (or std::terminate if not linked)
		// For header-only implementation, we'll use an infinite loop
		// which satisfies [[noreturn]] and prevents undefined behavior

		// ADD RSP, 40  (cleanup - though we never return)
	emitAddRSP(40);

		// Infinite loop (satisfies [[noreturn]])
		// loop: JMP loop
	emitJumpUnconditional(-2);  // JMP $-2 (jump to self)

		// Calculate function length
	uint32_t function_length = static_cast<uint32_t>(textSectionData.size()) - function_offset;

		// Add function symbol (extern "C" linkage - no name mangling)
	writer.add_function_symbol("__dynamic_cast_throw_bad_cast", function_offset, 0, Linkage::C, /* is_inline */ false);
	writer.update_function_length("__dynamic_cast_throw_bad_cast", function_length);
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::patchBranches() {
		// Patch all pending branch instructions with correct offsets
	for (const auto& branch : pending_branches_) {
		auto label_it = label_positions_.find(branch.target_label);
		if (label_it == label_positions_.end()) {
				// Phase 5: Convert StringHandle to string_view for logging
			FLASH_LOG(Codegen, Error, "Label not found: ", StringTable::getStringView(branch.target_label));
			continue;
		}

		uint32_t label_offset = label_it->second;
		uint32_t branch_end = branch.patch_position + 4; // Position after the 4-byte offset

			// Calculate relative offset (target - current position)
		int32_t relative_offset = static_cast<int32_t>(label_offset) - static_cast<int32_t>(branch_end);

			// Patch the offset in little-endian format
		textSectionData[branch.patch_position + 0] = static_cast<uint8_t>(relative_offset & 0xFF);
		textSectionData[branch.patch_position + 1] = static_cast<uint8_t>((relative_offset >> 8) & 0xFF);
		textSectionData[branch.patch_position + 2] = static_cast<uint8_t>((relative_offset >> 16) & 0xFF);
		textSectionData[branch.patch_position + 3] = static_cast<uint8_t>((relative_offset >> 24) & 0xFF);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::finalizeFunctionBranches() {
	patchBranches();
	pending_branches_.clear();
	label_positions_.clear();
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::patchElfCatchFilterValues(std::span<const ObjectFileWriter::TryBlockInfo> try_blocks) {
	if (elf_catch_filter_patches_.empty())
		return;

		// Build the type table in the SAME order as ElfFileWriter_EH.cpp will build it.
		// ElfFileWriter uses an event-sweep that adds a try block's handler type the first
		// time that block is innermost in a code region. For nested try blocks, the innermost
		// (narrowest range) block is encountered first when they share the same start offset.
		//
		// We replicate this ordering by sorting try_blocks:
		//   Primary key:   try_start_offset ascending  (earlier-starting blocks first)
		//   Secondary key: range size ascending         (smaller range = inner block first,
		//                                                 used when two blocks start at the
		//                                                 same offset)
		//
		// This ensures that for immediately-nested tries (same start offset), the inner
		// try's handler type is added to the table before the outer try's handler type,
		// exactly matching the event-sweep order in ElfFileWriter_EH.cpp.
	std::vector<size_t> sorted_indices(try_blocks.size());
	std::iota(sorted_indices.begin(), sorted_indices.end(), 0);
	std::sort(sorted_indices.begin(), sorted_indices.end(),
			  [&](size_t a, size_t b) {
				  const auto& ta = try_blocks[a];
				  const auto& tb = try_blocks[b];
				  if (ta.try_start_offset != tb.try_start_offset)
					  return ta.try_start_offset < tb.try_start_offset;
				  uint32_t ra = ta.try_end_offset - ta.try_start_offset;
				  uint32_t rb = tb.try_end_offset - tb.try_start_offset;
				  return ra < rb;
			  });

	std::vector<std::string> type_table;
	for (size_t idx : sorted_indices) {
		const auto& try_block = try_blocks[idx];
		for (const auto& handler : try_block.catch_handlers) {
			if (!handler.is_catch_all && !handler.type_name.empty()) {
				std::string typeinfo_sym = writer.get_typeinfo_symbol(handler.type_name);
				if (std::find(type_table.begin(), type_table.end(), typeinfo_sym) == type_table.end()) {
					type_table.push_back(typeinfo_sym);
				}
			}
		}
	}

		// Add NULL entry for catch-all (same as LSDAGenerator's generate() does)
	bool has_catch_all = false;
	for (const auto& try_block : try_blocks) {
		for (const auto& handler : try_block.catch_handlers) {
			if (handler.is_catch_all) {
				has_catch_all = true;
				break;
			}
		}
		if (has_catch_all)
			break;
	}
	if (has_catch_all) {
		if (std::find(type_table.begin(), type_table.end(), "") == type_table.end()) {
			type_table.push_back("");
		}
	}

	int table_size = static_cast<int>(type_table.size());

		// Now compute filters and patch each CMP instruction
	for (const auto& patch : elf_catch_filter_patches_) {
			// Find this handler's type in the correct try block
		int filter = 0;
		if (patch.try_block_index < try_blocks.size() &&
			patch.handler_index < try_blocks[patch.try_block_index].catch_handlers.size()) {
			const auto& handler = try_blocks[patch.try_block_index].catch_handlers[patch.handler_index];
			if (handler.is_catch_all) {
				auto it = std::find(type_table.begin(), type_table.end(), "");
				if (it != type_table.end()) {
					filter = table_size - static_cast<int>(std::distance(type_table.begin(), it));
				}
			} else if (!handler.type_name.empty()) {
				std::string typeinfo_sym = writer.get_typeinfo_symbol(handler.type_name);
				auto it = std::find(type_table.begin(), type_table.end(), typeinfo_sym);
				if (it != type_table.end()) {
					filter = table_size - static_cast<int>(std::distance(type_table.begin(), it));
				}
			}
		}
			// Patch the IMM32 in textSectionData
		auto bytes = std::bit_cast<std::array<uint8_t, 4>>(static_cast<int32_t>(filter));
		for (int i = 0; i < 4; i++) {
			textSectionData[patch.patch_offset + i] = bytes[i];
		}
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::addLineMapping(uint32_t line_number, int32_t manual_offset) {
	if (current_function_name_.isValid()) {
		uint32_t code_offset = static_cast<uint32_t>(textSectionData.size()) - current_function_offset_ + manual_offset;
		writer.add_line_mapping(code_offset, line_number);
	}
}

template <class TWriterClass>
void IrToObjConverter<TWriterClass>::logAsmEmit(const char* context, const uint8_t* bytes, size_t count) {
	if (!FLASH_LOG_ENABLED(Codegen, Debug))
		return;

	std::string hex_bytes;
	for (size_t i = 0; i < count; ++i) {
		char buf[8];
		snprintf(buf, sizeof(buf), "%02X ", bytes[i]);
		hex_bytes += buf;
	}
	std::string msg = std::string("[ASM] ") + context + ": " + hex_bytes;
	FLASH_LOG(Codegen, Debug, msg);
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::isGlobalVariable(StringHandle name) const {
	for (const auto& global : global_variables_) {
		if (global.name == name) {
			return true;
		}
	}
	return false;
}

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::CatchHandler::is_reference() const { return ref_qualifier != CVReferenceQualifier::None; }

template <class TWriterClass>
bool IrToObjConverter<TWriterClass>::CatchHandler::is_rvalue_reference() const { return ref_qualifier == CVReferenceQualifier::RValueReference; }

#if !defined(UNITY_BUILD) || defined(UNITY_SHARD_BACKEND)
template void IrToObjConverter<ObjectFileWriter>::convert(const Ir&, const std::string_view, const std::string_view, bool);
#if defined(__linux__) || defined(__unix__) || defined(__APPLE__)
template void IrToObjConverter<ElfFileWriter>::convert(const Ir&, const std::string_view, const std::string_view, bool);
#endif
#endif
