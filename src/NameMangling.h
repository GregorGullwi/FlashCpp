#pragma once

#include "AstNodeTypes.h"
#include "CanonicalTypeAdapter.h"
#include "IRTypes.h"
#include "ManglingTelemetry.h"
#include "StringBuilder.h"
#include "SymbolTable.h"
#include "TemplateEnvironment.h"
#include "TemplateRegistry.h"
#include "TypeTraitEvaluator.h"
#include "CompileError.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <unordered_map>
#include <unordered_set>

// =============================================================================
// Name Mangling Utilities - Unified Architecture
// =============================================================================
//
// This module provides cross-platform C++ name mangling support for both
// MSVC and Itanium (Linux/Unix) mangling styles.
//
// ARCHITECTURE:
//
// 1. **Entry Points** (use these):
//    - generateMangledNameFromNode(FunctionDeclarationNode, ...)
//    - generateMangledNameFromNode(ConstructorDeclarationNode, ...)
//    - generateMangledNameFromNode(DestructorDeclarationNode, ...)
//    - generateMangledName(func_name, return_type, params, ...)
//
// 2. **Style Selection**:
//    All entry points automatically check g_mangling_style and dispatch to
//    the appropriate implementation (Itanium or MSVC).
//
// 3. **Implementation Functions**:
//    - generateItaniumMangledName(...) - Itanium C++ ABI (used on Linux/Unix)
//    - generateMangledNameForConstructor(...) - target-style constructor mangling
//    - generateMangledNameForDestructor(...) - MSVC destructor mangling
//    - MSVC regular function mangling (inline in generateMangledName)
//
// 4. **Special Handling**:
//    - Constructors and destructors in Itanium ABI are treated as regular
//      functions with special markers (C1/C2 for constructors, D1/D2 for destructors)
//    - MSVC has dedicated mangling schemes for constructors (??0) and destructors (??1)
//    - Nested classes require proper component splitting (e.g., "Outer::Inner" → "5Outer5Inner")
//
// =============================================================================

namespace NameMangling {

template<typename OutputType>
inline void appendHexNttpBits(OutputType& output, uint64_t bits, size_t digits) {
	static constexpr char hex_digits[] = "0123456789abcdef";
	const size_t significant_digits = std::min<size_t>(digits, 16);
	for (size_t i = 0; i < digits - significant_digits; ++i) {
		output += '0';
	}
	for (size_t i = significant_digits; i != 0; --i) {
		output += hex_digits[(bits >> ((i - 1) * 4)) & 0xf];
	}
}

// Mangling style enum for cross-platform support
enum class ManglingStyle {
	MSVC,	  // Microsoft Visual C++ name mangling (Windows default)
	Itanium	// Itanium C++ ABI name mangling (Linux/Unix default)
};

enum class ConstructorVariant {
	Complete,
	BaseObject
};

// MSVC splits the destructor of a class with virtual bases. The complete-object
// variant destroys the virtual bases after the base-subobject variant has run.
// The deleting variants additionally release the storage and occupy vtable slots.
enum class DestructorVariant {
	CompleteObject,
	BaseObject,
	ScalarDeleting,
	VectorDeleting
};

// Global mangling style - managed via CompileContext::setManglingStyle()
// Default is platform-dependent but changeable for cross-compilation
inline ManglingStyle g_mangling_style =
#if defined(_WIN32) || defined(_WIN64)
	ManglingStyle::MSVC;
#else
	ManglingStyle::Itanium;
#endif

// A mangled name stored as a string_view pointing to stable storage
// (typically from StringBuilder::commit() which uses ChunkedStringAllocator)
//
// IMPORTANT: When constructing from string_view, the caller must ensure the underlying
// storage remains valid for the lifetime of the MangledName. Typically this means using
// StringBuilder::commit() which stores strings in the global ChunkedStringAllocator.
class MangledName {
public:
	// Default: empty name
	MangledName() : storage_{} {}

	// Construct from committed string_view (preferred - zero allocation)
	// Note: The caller must ensure the string_view's storage outlives this MangledName
	explicit MangledName(std::string_view committed_sv)
		: storage_(StringTable::getOrInternStringHandle(committed_sv)) {}
	explicit MangledName(StringHandle committed_sv)
		: storage_(committed_sv) {}

	// Always returns a string_view (zero-copy)
	std::string_view view() const { return StringTable::getStringView(storage_); }

	// Implicit conversion to string_view for convenience
	operator std::string_view() const { return StringTable::getStringView(storage_); }
	operator StringHandle() const { return storage_; }

	// Check if empty
	bool empty() const { return !storage_.isValid(); }

	// Comparison operators
	bool operator==(const MangledName& other) const { return storage_ == other.storage_; }
	bool operator==(std::string_view other) const { return storage_ == other; }
	bool operator<(const MangledName& other) const { return storage_ < other.storage_; }

private:
	StringHandle storage_;
};

inline StringHandle generateSecondaryVTableSymbol(const StructTypeInfo& complete, const StructTypeInfo& base, size_t base_offset,
	std::string_view legacy_complete_name, std::string_view legacy_base_name) {
	// Reuse the primary encodings so each component follows the same owner and specialization rules as its own vtable.
	const bool itanium = g_mangling_style == ManglingStyle::Itanium;
	const std::string_view most_derived_name = itanium ? complete.vtable_symbol : legacy_complete_name;
	const std::string_view base_name = itanium ? base.vtable_symbol : legacy_base_name;
	if (itanium && (most_derived_name.empty() || base_name.empty())) {
		throw InternalError("Secondary vtable requires complete and base primary vtable symbols");
	}
	StringBuilder builder;
	builder.append("$flash$vtable$").append(most_derived_name.size()).append(most_derived_name).append("$").append(base_offset).append("$")
		.append(base_name.size()).append(base_name);
	const StringHandle symbol = StringTable::getOrInternStringHandle(builder.preview());
	builder.reset();
	return symbol;
}

template <typename OutputType>
inline void appendItaniumQualifiedTypeName(OutputType& output, std::string_view qualified_name) {
	if (qualified_name.empty()) {
		return;
	}

	// Collect all components without a fixed-size limit.
	std::vector<std::string_view> components;
	size_t start = 0;
	while (start < qualified_name.size()) {
		size_t end = qualified_name.find("::", start);
		if (end == std::string_view::npos) {
			end = qualified_name.size();
		}
		components.push_back(qualified_name.substr(start, end - start));
		start = (end == qualified_name.size()) ? end : end + 2;
	}

	if (components.size() == 1) {
		if (components[0] == "std") {
			output += "St";
		} else {
			output += std::to_string(components[0].size());
			output += components[0];
		}
		return;
	}

	if (components[0] == "std" && components.size() == 2) {
		output += "St";
		output += std::to_string(components[1].size());
		output += components[1];
		return;
	}

	output += 'N';
	for (const auto& comp : components) {
		if (comp == "std") {
			output += "St";
		} else {
			output += std::to_string(comp.size());
			output += comp;
		}
	}
	output += 'E';
}

inline std::string generateItaniumSpecialName(std::string_view prefix, std::string_view qualified_name) {
	StringBuilder builder;
	builder.append(prefix);
	appendItaniumQualifiedTypeName(builder, qualified_name);
	return std::string(builder.commit());
}

inline std::string generateItaniumEncodedTypeName(std::string_view qualified_name) {
	StringBuilder builder;
	appendItaniumQualifiedTypeName(builder, qualified_name);
	return std::string(builder.commit());
}

template <typename OutputType>
inline void appendItaniumTypeCode(OutputType& output, const TypeSpecifierNode& type_node, bool is_function_parameter);

template <typename OutputType>
void appendTypeCode(OutputType& output, const TypeSpecifierNode& type_node);

// Helper to append CV-qualifier code (A/B/C/D) to output
inline void appendCVQualifier(auto& output, CVQualifier cv) {
	if (cv == CVQualifier::None) {
		output += 'A';
	} else if (cv == CVQualifier::Const) {
		output += 'B';
	} else if (cv == CVQualifier::Volatile) {
		output += 'C';
	} else if (cv == CVQualifier::ConstVolatile) {
		output += 'D';
	}
}

template <typename OutputType>
inline void appendMsvcReversedQualifiedName(
	OutputType& output,
	std::string_view qualified_name) {
	if (qualified_name.empty()) {
		return;
	}

	size_t component_end = qualified_name.size();
	while (component_end > 0) {
		size_t separator = qualified_name.rfind("::", component_end - 1);
		size_t component_start = separator == std::string_view::npos
									 ? 0
									 : separator + 2;
		output += qualified_name.substr(component_start, component_end - component_start);
		if (separator == std::string_view::npos) {
			break;
		}
		output += '@';
		component_end = separator;
	}
}

inline std::string_view getMsvcMemberPointerClassName(
	const TypeSpecifierNode& type_node) {
	if (type_node.has_member_class()) {
		return StringTable::getStringView(type_node.member_class_name());
	}
	if (type_node.has_function_signature()) {
		const FunctionSignature& sig = type_node.function_signature();
		if (sig.class_name.isValid()) {
			return sig.class_name.view();
		}
	}
	return {};
}

// Published specialization TypeInfo for a canonical class TypeId. Prefer the
// specialization's own TypeInfo over the primary-pattern record used for layout.
inline const TypeInfo* tryFindPublishedClassTypeInfoForCanonicalOwner(
	CanonicalTypeTable& table,
	TypeId class_type) {
	const CanonicalTypeKind kind = table.node(class_type).kind;
	if (kind == CanonicalTypeKind::Record) {
		return tryFindTypeInfoByEntityId(table.recordEntity(class_type));
	}
	if (kind != CanonicalTypeKind::TemplateSpecialization &&
		!isCanonicalClassTypeKind(kind)) {
		return nullptr;
	}
	for (size_t slot = 1; slot < getTypeInfoCount(); ++slot) {
		const TypeInfo* const type_info = tryGetTypeInfo(TypeIndex{slot});
		if (type_info == nullptr || type_info->getStructInfo() == nullptr) {
			continue;
		}
		CanonicalTypeTransaction transaction(table);
		const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, *type_info);
		if (imported.status == CanonicalTypeImportStatus::Supported && imported.type == class_type) {
			transaction.commit();
			return type_info;
		}
	}
	return nullptr;
}

// A published name component contains one source identifier. Registry spellings
// carrying a template hash or a qualified name cannot encode as one component.
inline bool isSimplePublishedName(std::string_view name) {
	return !name.empty() && name.find('$') == std::string_view::npos && name.find("::") == std::string_view::npos;
}

inline bool isAbiIdentifierComponent(std::string_view name) {
	if (name.empty()) {
		return false;
	}
	const auto is_alpha = [](unsigned char c) {
		return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
	};
	const auto is_alnum = [&](unsigned char c) {
		return is_alpha(c) || (c >= '0' && c <= '9');
	};
	if (!is_alpha(static_cast<unsigned char>(name.front()))) {
		return false;
	}
	for (const unsigned char c : name.substr(1)) {
		if (!is_alnum(c)) {
			return false;
		}
	}
	return true;
}

// A template name component uses the source primary spelling.
inline std::string_view tryGetPublishedSimpleTemplatePrimaryName(CanonicalTypeTable& table, TypeId specialization) {
	const TypeInfo* const type_info = tryFindPublishedClassTypeInfoForCanonicalOwner(table, specialization);
	if (type_info == nullptr || !type_info->baseTemplateName().isValid()) {
		return {};
	}
	const std::string_view primary = StringTable::getStringView(type_info->baseTemplateName());
	if (!isSimplePublishedName(primary)) {
		return {};
	}
	return primary;
}

// Ordered member-pointer components publish their declaring class as EntityId or
// TypeId. Resolve the published specialization/record TypeInfo without collapsing
// TemplateSpecialization owners to their primary pattern. Flat spelling remains a
// legacy fallback for non-identity declarators.
inline const TypeInfo* tryResolvePublishedMemberPointerOwnerTypeInfo(
	EntityId owner_entity,
	TypeId owner_type,
	const TypeSpecifierNode& flat_fallback) {
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	owner_type = resolvePublishedCanonicalOwner(table, owner_type);
	if (owner_type) {
		if (const TypeInfo* owner_info = tryFindPublishedClassTypeInfoForCanonicalOwner(table, owner_type)) {
			return owner_info;
		}
	}
	if (owner_entity) {
		if (const TypeInfo* owner_info = tryFindTypeInfoByEntityId(owner_entity)) {
			return owner_info;
		}
	}
	if (flat_fallback.has_member_class()) {
		const auto type_it = getTypesByNameMap().find(flat_fallback.member_class_name());
		if (type_it != getTypesByNameMap().end()) {
			return type_it->second;
		}
	}
	if (flat_fallback.has_member_class_entity()) {
		return tryFindTypeInfoByEntityId(flat_fallback.member_class_entity());
	}
	if (flat_fallback.has_member_class_type_id()) {
		return tryFindPublishedClassTypeInfoForCanonicalOwner(
			table,
			resolvePublishedCanonicalOwner(table, flat_fallback.member_class_type_id()));
	}
	return nullptr;
}

template <typename OutputType>
inline void appendMsvcUnsignedNumber(OutputType& output, uint64_t value) {
	if (value >= 1 && value <= 10) {
		output += static_cast<char>('0' + static_cast<int>(value) - 1);
		return;
	}
	char digits[16];
	size_t count = 0;
	if (value == 0) {
		digits[count++] = 'A';
	} else {
		while (value != 0) {
			digits[count++] = static_cast<char>('A' + (value & 0xf));
			value >>= 4;
		}
	}
	while (count > 0) {
		output += digits[--count];
	}
	output += '@';
}

// MSVC encodes integers as [?] <0-9 for 1..10> | <A-P hex digits> @.
template <typename OutputType>
inline void appendMsvcNumber(OutputType& output, int64_t number) {
	uint64_t magnitude = static_cast<uint64_t>(number);
	if (number < 0) {
		output += '?';
		magnitude = 0 - magnitude;
	}
	appendMsvcUnsignedNumber(output, magnitude);
}

// MSVC operator-name codes used inside template-ids. Conversion operators are
// not in this enum and carry their target type instead.
inline std::string_view msvcOperatorNameCode(OverloadableOperator op) {
	switch (op) {
	case OverloadableOperator::Assign:
	case OverloadableOperator::CopyAssign:
	case OverloadableOperator::MoveAssign:
		return "?4";
	case OverloadableOperator::Plus: return "?H";
	case OverloadableOperator::Minus: return "?G";
	case OverloadableOperator::Multiply: return "?D";
	case OverloadableOperator::Divide: return "?K";
	case OverloadableOperator::Modulo: return "?L";
	case OverloadableOperator::PlusAssign: return "?Y";
	case OverloadableOperator::MinusAssign: return "?Z";
	case OverloadableOperator::MultiplyAssign: return "?X";
	case OverloadableOperator::DivideAssign: return "?_0";
	case OverloadableOperator::ModuloAssign: return "?_1";
	case OverloadableOperator::BitwiseAnd: return "?I";
	case OverloadableOperator::BitwiseOr: return "?U";
	case OverloadableOperator::BitwiseXor: return "?T";
	case OverloadableOperator::BitwiseNot: return "?S";
	case OverloadableOperator::LeftShift: return "?6";
	case OverloadableOperator::RightShift: return "?5";
	case OverloadableOperator::AndAssign: return "?_4";
	case OverloadableOperator::OrAssign: return "?_5";
	case OverloadableOperator::XorAssign: return "?_6";
	case OverloadableOperator::LeftShiftAssign: return "?_3";
	case OverloadableOperator::RightShiftAssign: return "?_2";
	case OverloadableOperator::Equal: return "?8";
	case OverloadableOperator::NotEqual: return "?9";
	case OverloadableOperator::Less: return "?M";
	case OverloadableOperator::Greater: return "?O";
	case OverloadableOperator::LessEqual: return "?N";
	case OverloadableOperator::GreaterEqual: return "?P";
	case OverloadableOperator::Spaceship: return "?__M";
	case OverloadableOperator::LogicalNot: return "?7";
	case OverloadableOperator::LogicalAnd: return "?V";
	case OverloadableOperator::LogicalOr: return "?W";
	case OverloadableOperator::Increment: return "?E";
	case OverloadableOperator::Decrement: return "?F";
	case OverloadableOperator::Arrow: return "?C";
	case OverloadableOperator::ArrowStar: return "?J";
	case OverloadableOperator::Subscript: return "?A";
	case OverloadableOperator::Call: return "?R";
	case OverloadableOperator::Comma: return "?Q";
	case OverloadableOperator::New: return "?2";
	case OverloadableOperator::Delete: return "?3";
	case OverloadableOperator::NewArray: return "?_U";
	case OverloadableOperator::DeleteArray: return "?_V";
	default: return {};
	}
}

inline std::string_view msvcFunctionTemplateNameCode(StringHandle primary_name, OverloadableOperator operator_kind) {
	// The conversion target is encoded as the result type after the member qualifiers.
	if (operator_kind == OverloadableOperator::None && primary_name.view().starts_with("operator ")) {
		return "?B";
	}
	return msvcOperatorNameCode(operator_kind);
}

template <typename OutputType>
inline void appendMsvcTemplateArgCode(OutputType& output, const TypeInfo::TemplateArgInfo& arg);

template <typename OutputType>
inline void appendMsvcPublishedClassNestedName(OutputType& output, const TypeInfo& type_info) {
	if (type_info.isTemplateInstantiation()) {
		const StringHandle primary_name = type_info.baseTemplateName();
		if (!primary_name.isValid()) {
			throw InternalError("MSVC name mangling: specialization missing primary template name");
		}
		output += "?$";
		output += primary_name.view();
		output += '@';
		for (const TypeInfo::TemplateArgInfo& arg : type_info.templateArgs()) {
			appendMsvcTemplateArgCode(output, arg);
		}
		const NamespaceHandle ns = type_info.sourceNamespace().isValid()
			? type_info.sourceNamespace()
			: type_info.namespaceHandle();
		const std::vector<std::string_view> namespace_path = buildNamespacePathFromHandle(ns);
		for (auto it = namespace_path.rbegin(); it != namespace_path.rend(); ++it) {
			output += '@';
			output += *it;
		}
		return;
	}
	const std::string_view type_name = StringTable::getStringView(type_info.name());
	if (type_name.find("::") != std::string_view::npos ||
		!type_info.namespaceHandle().isValid() ||
		type_info.namespaceHandle().isGlobal()) {
		appendMsvcReversedQualifiedName(output, type_name);
		return;
	}
	appendMsvcReversedQualifiedName(
		output,
		gNamespaceRegistry.buildQualifiedIdentifier(
			type_info.namespaceHandle(), type_info.name()).view());
}

template <typename OutputType>
inline bool tryAppendMsvcMemberPointerOwnerNestedName(
	OutputType& output,
	EntityId owner_entity,
	TypeId owner_type,
	const TypeSpecifierNode& flat_fallback) {
	if (const TypeInfo* owner_info = tryResolvePublishedMemberPointerOwnerTypeInfo(
			owner_entity, owner_type, flat_fallback)) {
		appendMsvcPublishedClassNestedName(output, *owner_info);
		return true;
	}
	const std::string_view flat_name = getMsvcMemberPointerClassName(flat_fallback);
	if (flat_name.empty()) {
		return false;
	}
	appendMsvcReversedQualifiedName(output, flat_name);
	return true;
}

template <typename OutputType>
inline bool tryAppendMsvcOrderedMemberPointerOwnerNestedName(
	OutputType& output,
	const DeclaratorComponent& component,
	const TypeSpecifierNode& type_node) {
	if (component.kind != DeclaratorComponentKind::MemberObjectPointer &&
		component.kind != DeclaratorComponentKind::MemberFunctionPointer) {
		return tryAppendMsvcMemberPointerOwnerNestedName(
			output, {}, {}, type_node);
	}
	return tryAppendMsvcMemberPointerOwnerNestedName(
		output,
		component.memberOwnerEntity(),
		component.memberOwnerType(),
		type_node);
}

inline TypeIndex resolveTypeAliasIndex(TypeIndex idx);

inline TypeSpecifierNode buildFunctionTypeComponentForMangling(
	const FunctionType& type) {
	if (type.template_parameter_name.isValid() || type.is_pack_expansion) {
		StringBuilder message;
		message.append("Dependent function type component");
		if (type.template_parameter_name.isValid()) {
			message
				.append(" '")
				.append(type.template_parameter_name.view())
				.append("'");
		}
		message.append(" reached name mangling");
		throw InternalError(std::string(message.commit()));
	}
	TypeSpecifierNode type_spec = typeSpecifierFromFunctionType(type);
	type_spec.set_type_index(resolveTypeAliasIndex(type_spec.type_index()));
	return type_spec;
}

inline TypeSpecifierNode buildFunctionSignatureReturnTypeForMangling(
	const FunctionSignature& sig) {
	if (sig.hasStructuredTypes()) {
		return buildFunctionTypeComponentForMangling(sig.return_type());
	}
	return typeSpecifierFromTypeIndexProjection(
		resolveTypeAliasIndex(sig.return_type_index),
		sig.return_pointer_depth,
		sig.return_reference_qualifier);
}

// An interleaved member-function-pointer declarator stores the callable's
// return declarator in the ordered spine after the member-pointer component
// (for example `int* (Owner::*)()`). The signature return keeps a compatibility
// shape that can duplicate the spine, so fold the trailing components onto the
// return base to recover the complete return type for ABI mangling.
inline TypeSpecifierNode applyOrderedReturnComponentsForMangling(
	TypeSpecifierNode return_type,
	std::span<const DeclaratorComponent> components) {
	if (components.empty()) {
		return return_type;
	}
	return_type.clear_declarator_shape();
	return_type.set_ordered_declarator(std::vector<DeclaratorComponent>(
		components.begin(), components.end()));
	return return_type;
}

template <typename OutputType>
inline void appendMsvcCallingConventionCode(
	OutputType& output,
	CallingConvention calling_convention) {
	switch (calling_convention) {
	case CallingConvention::Default:
	case CallingConvention::Cdecl:
	case CallingConvention::Stdcall:
	case CallingConvention::Fastcall:
	case CallingConvention::Thiscall:
		// The supported MSVC target is x64, where these conventions use the
		// default ABI and share its function-type encoding.
		output += 'A';
		return;
	case CallingConvention::Vectorcall:
		output += 'Q';
		return;
	case CallingConvention::Clrcall:
		output += 'M';
		return;
	}
	throw InternalError("MSVC name mangling: unsupported calling convention");
}

template <typename OutputType>
inline void appendMsvcFunctionSignatureTypeCode(
	OutputType& output,
	const FunctionSignature& sig) {
	appendMsvcCallingConventionCode(output, sig.calling_convention);
	appendTypeCode(output, buildFunctionSignatureReturnTypeForMangling(sig));
	if (sig.hasStructuredTypes()) {
		if (sig.parameter_types().empty()) {
			output += 'X';
		} else {
			for (const FunctionType& parameter_type : sig.parameter_types()) {
				appendTypeCode(
					output,
					buildFunctionTypeComponentForMangling(parameter_type)
						.adjusted_function_parameter_type());
			}
			output += '@';
		}
	} else if (sig.parameter_type_indices.empty()) {
		output += 'X';
	} else {
		for (const TypeIndex parameter_type : sig.parameter_type_indices) {
			TypeSpecifierNode parameter_spec(
				resolveTypeAliasIndex(parameter_type),
				TypeQualifier::None,
				0,
				Token{},
				CVQualifier::None);
			appendTypeCode(
				output, parameter_spec.adjusted_function_parameter_type());
		}
		output += '@';
	}
	output += sig.is_noexcept ? "_E" : "Z";
}

template <typename OutputType>
inline void appendMsvcMemberFunctionNameQualifierCode(OutputType& output, bool is_const_method, ReferenceQualifier function_ref_qualifier) {
	output += "QE";
	if (function_ref_qualifier == ReferenceQualifier::LValueReference) {
		output += 'G';
	} else if (function_ref_qualifier == ReferenceQualifier::RValueReference) {
		output += 'H';
	}
	output += is_const_method ? "BA" : "AA";
}

template <typename OutputType>
inline void appendMsvcThisQualifierCode(OutputType& output, ReferenceQualifier ref, CVQualifier cv) {
	output += 'E';
	if (ref == ReferenceQualifier::LValueReference) {
		output += 'G';
	} else if (ref == ReferenceQualifier::RValueReference) {
		output += 'H';
	}
	appendCVQualifier(output, cv);
}

template <typename OutputType>
inline void appendMsvcMemberFunctionPointerQualifierCode(OutputType& output, const FunctionSignature& sig) {
	const CVQualifier cv = (sig.is_const ? CVQualifier::Const : CVQualifier::None) | (sig.is_volatile ? CVQualifier::Volatile : CVQualifier::None);
	appendMsvcThisQualifierCode(output, sig.function_reference_qualifier, cv);
	// MSVC encodes the callable's calling convention between its cv-qualifier
	// and return type, mirroring the free-function signature encoding.
	appendMsvcCallingConventionCode(output, sig.calling_convention);
}

// Resolve a TypeIndex through any TypeAlias chain to get the underlying concrete TypeIndex.
// Needed so that typedef'd types in FunctionSignature produce correct mangled names.
inline TypeIndex resolveTypeAliasIndex(TypeIndex idx) {
	constexpr size_t MAX_TYPEDEF_CHAIN_DEPTH = 16;
	for (size_t depth = 0; depth < MAX_TYPEDEF_CHAIN_DEPTH; ++depth) {
		if (idx.category() != TypeCategory::TypeAlias)
			break;
		if (idx.index() >= getTypeInfoCount())
			break;
		TypeIndex underlying = getTypeInfo(idx).type_index_;
		if (!underlying.is_valid() || underlying == idx)
			break;
		idx = underlying;
	}
	return idx;
}

inline TypeSpecifierNode normalizeTypeSpecifierForMangling(TypeSpecifierNode type_node) {
	const TypeIndex original_index = type_node.type_index();
	if (!original_index.is_valid()) {
		return type_node;
	}

	const auto raw_category = static_cast<uint8_t>(type_node.category());
	constexpr auto max_valid_category = static_cast<uint8_t>(TypeCategory::Template);
	const bool category_out_of_range = raw_category > max_valid_category;

	const ResolvedAliasTypeInfo alias_info = resolveAliasTypeInfo(original_index);
	if (alias_info.type_index.is_valid()) {
		const TypeCategory resolved_category = alias_info.typeEnum();
		const bool should_use_resolved_category =
			category_out_of_range ||
			type_node.category() == TypeCategory::Invalid ||
			type_node.category() == TypeCategory::TypeAlias ||
			(type_node.category() == TypeCategory::UserDefined && resolved_category != TypeCategory::UserDefined) ||
			(type_node.category() == TypeCategory::Template && resolved_category != TypeCategory::Template);
		if (should_use_resolved_category) {
			type_node.set_type_index(alias_info.type_index.withCategory(resolved_category));
		}
		if (!type_node.has_function_signature() && alias_info.function_signature.has_value()) {
			type_node.set_function_signature(*alias_info.function_signature);
		}
		if (alias_info.has_member_class_owner()) {
			applyResolvedAliasMemberOwner(type_node, alias_info);
		} else if (alias_info.member_class_name.has_value()) {
			type_node.set_member_class_name(*alias_info.member_class_name);
		}
	}

	if ((category_out_of_range || type_node.category() == TypeCategory::Invalid) && type_node.type_index().is_valid()) {
		if (const TypeInfo* type_info = tryGetTypeInfo(type_node.type_index())) {
			type_node.set_type_index(type_node.type_index().withCategory(type_info->typeEnum()));
			if (type_node.size_in_bits() == 0 && type_info->hasStoredSize()) {
				type_node.set_size_in_bits(type_info->sizeInBits());
			}
		}
	}

	return type_node;
}

inline TemplateTypeArg normalizeTemplateTypeArgForMangling(TemplateTypeArg arg) {
	if (!arg.type_index.is_valid()) {
		return arg;
	}

	const auto raw_category = static_cast<uint8_t>(arg.category());
	constexpr auto max_valid_category = static_cast<uint8_t>(TypeCategory::Template);
	const bool category_out_of_range = raw_category > max_valid_category;

	const ResolvedAliasTypeInfo alias_info = resolveAliasTypeInfo(arg.type_index);
	if (alias_info.type_index.is_valid()) {
		const TypeCategory resolved_category = alias_info.typeEnum();
		const bool should_use_resolved_category =
			category_out_of_range ||
			arg.category() == TypeCategory::Invalid ||
			arg.category() == TypeCategory::TypeAlias ||
			(arg.category() == TypeCategory::UserDefined && resolved_category != TypeCategory::UserDefined) ||
			(arg.category() == TypeCategory::Template && resolved_category != TypeCategory::Template);
		if (should_use_resolved_category) {
			arg.type_index = alias_info.type_index.withCategory(resolved_category);
		}
		if (!arg.hasFunctionSignature() && alias_info.function_signature.has_value()) {
			arg.setFunctionSignature(*alias_info.function_signature);
		}
		if (!arg.member_class_name.isValid() && alias_info.member_class_name.has_value()) {
			arg.member_class_name = *alias_info.member_class_name;
		}
	}

	if ((category_out_of_range || arg.category() == TypeCategory::Invalid) && arg.type_index.is_valid()) {
		if (const TypeInfo* type_info = tryGetTypeInfo(arg.type_index)) {
			arg.type_index = arg.type_index.withCategory(type_info->typeEnum());
		}
	}

	return arg;
}

inline const StructMember* tryResolveMemberObjectPointerMemberRecursive(
	const StructTypeInfo* struct_info,
	StringHandle member_name) {
	if (struct_info == nullptr) {
		return nullptr;
	}
	for (const StructMember& member : struct_info->members) {
		if (member.name == member_name) {
			return &member;
		}
	}
	for (const BaseClassSpecifier& base : struct_info->base_classes) {
		const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index);
		if (base_type_info == nullptr || base_type_info->getStructInfo() == nullptr) {
			continue;
		}
		if (const StructMember* resolved = tryResolveMemberObjectPointerMemberRecursive(
				base_type_info->getStructInfo(),
				member_name)) {
			return resolved;
		}
	}
	return nullptr;
}

inline const StructMember* tryResolveMemberObjectPointerMember(const FlashCpp::NonTypeValueIdentity& identity) {
	if (!identity.member_class_name.isValid() || !identity.member_name.isValid()) {
		return nullptr;
	}
	auto type_it = getTypesByNameMap().find(identity.member_class_name);
	if (type_it == getTypesByNameMap().end() || type_it->second == nullptr) {
		return nullptr;
	}
	const StructTypeInfo* struct_info = type_it->second->getStructInfo();
	return tryResolveMemberObjectPointerMemberRecursive(struct_info, identity.member_name);
}

template <typename OutputType>
inline void appendItaniumVendorExtendedTypeCode(
	OutputType& output,
	std::string_view prefix,
	size_t hash_value) {
	StringBuilder builder(gTemporaryChunkedStringAllocator);
	builder.append(prefix).append(static_cast<uint64_t>(hash_value));
	const std::string encoded_name(builder.preview());
	builder.reset();
	output += 'u';
	output += std::to_string(encoded_name.size());
	output += encoded_name;
}

template <typename OutputType>
inline void appendItaniumMemberFunctionTypeQualifiers(
	OutputType& output,
	const FunctionSignature& sig) {
	if (sig.is_const) {
		output += 'K';
	}
	if (sig.is_volatile) {
		output += 'V';
	}
	if (sig.is_noexcept) {
		output += "Do";
	}
}

template <typename OutputType>
inline void appendItaniumFunctionTypeCode(
	OutputType& output,
	const FunctionSignature& signature);

template <typename OutputType>
inline void appendItaniumMemberFunctionPointerTypeCode(
	OutputType& output,
	std::string_view class_name,
	const FunctionSignature& signature);

template <typename OutputType>
inline bool appendItaniumMemberPointerTypeCode(
	OutputType& output,
	const FlashCpp::NonTypeValueIdentity& identity);

template <typename OutputType>
inline void appendMsvcArrayExtent(OutputType& output, uint64_t value) {
	// MSVC encodes the small non-negative values used for array rank and
	// extents as digits. Larger values use its hexadecimal A..P form.
	if (value < 10) {
		output += static_cast<char>('0' + value);
		return;
	}
	char digits[16];
	size_t count = 0;
	do {
		digits[count++] = static_cast<char>('A' + (value & 0xf));
		value >>= 4;
	} while (value != 0);
	while (count != 0) {
		output += digits[--count];
	}
	output += '@';
}

// A projectable ordered callable declarator (`int (*)(int)`, `int (**)(int)`) is
// equivalent to its flat FunctionPointer projection. Materialize that form so the
// encoders' established FunctionPointer path handles it; only non-projectable
// ordered callables (a nested callable return) still need an ordered encoder.
inline bool tryMaterializeFlatCallableForMangling(TypeSpecifierNode& type_node) {
	if (!type_node.has_ordered_declarator() ||
		!type_node.ordered_declarator_has_legacy_projection() ||
		!type_node.has_function_signature()) {
		return false;
	}
	const std::span<const DeclaratorComponent> components = type_node.declarator_components();
	if (components.empty() || components.back().kind != DeclaratorComponentKind::Function) {
		return false;
	}
	for (size_t index = 0; index + 1 < components.size(); ++index) {
		if (components[index].kind != DeclaratorComponentKind::Pointer) {
			return false;
		}
	}
	TypeSpecifierNode flat(
		TypeCategory::FunctionPointer, TypeQualifier::None, 64, type_node.token(), CVQualifier::None);
	flat.set_function_signature(type_node.function_signature());
	if (components.size() - 1 > 1) {
		for (size_t index = 0; index + 1 < components.size(); ++index) {
			flat.add_pointer_level(components[index].cv_qualifier);
		}
	}
	type_node = flat;
	return true;
}

template <typename OutputType>
inline void appendMsvcOrderedDeclaratorTypeCode(
	OutputType& output,
	const TypeSpecifierNode& normalized) {
	const std::span<const DeclaratorComponent> components =
		normalized.declarator_components();
	for (size_t index = 0; index < components.size();) {
		const DeclaratorComponent& component = components[index];
		switch (component.kind) {
		case DeclaratorComponentKind::Pointer: {
			if (component.cv_qualifier == CVQualifier::None) {
				output += 'P';
			} else if (component.cv_qualifier == CVQualifier::Const) {
				output += 'Q';
			} else if (component.cv_qualifier == CVQualifier::Volatile) {
				output += 'R';
			} else if (component.cv_qualifier == CVQualifier::ConstVolatile) {
				output += 'S';
			} else {
				throw InternalError("MSVC name mangling: invalid ordered pointer qualifier");
			}
			// A pointer to a function is `P6<signature>` (the Function component
			// emits the `6`); a data pointer is `PE<pointee-cv>`.
			const bool pointee_is_function =
				index + 1 < components.size() &&
				components[index + 1].kind == DeclaratorComponentKind::Function;
			if (!pointee_is_function) {
				output += 'E';
				const CVQualifier pointee_cv = index + 1 == components.size()
					? normalized.cv_qualifier()
					: components[index + 1].kind == DeclaratorComponentKind::Pointer
						? components[index + 1].cv_qualifier
						: CVQualifier::None;
				appendCVQualifier(output, pointee_cv);
			}
			++index;
			break;
		}
		case DeclaratorComponentKind::LValueReference:
			output += "AE";
			appendCVQualifier(output,
				index + 1 < components.size() &&
				components[index + 1].kind == DeclaratorComponentKind::Pointer
					? components[index + 1].cv_qualifier
					: CVQualifier::None);
			++index;
			break;
		case DeclaratorComponentKind::RValueReference:
			output += "$$QE";
			appendCVQualifier(output,
				index + 1 < components.size() &&
				components[index + 1].kind == DeclaratorComponentKind::Pointer
					? components[index + 1].cv_qualifier
					: CVQualifier::None);
			++index;
			break;
		case DeclaratorComponentKind::Array: {
			const size_t array_begin = index;
			while (index < components.size() &&
				components[index].kind == DeclaratorComponentKind::Array) {
				if (components[index].payload == 0) {
					throw InternalError("MSVC name mangling: zero ordered array extent");
				}
				++index;
			}
			output += 'Y';
			appendMsvcArrayExtent(output, index - array_begin - 1);
			for (size_t array_index = array_begin; array_index < index; ++array_index) {
				appendMsvcArrayExtent(output, components[array_index].payload - 1);
			}
			break;
		}
		case DeclaratorComponentKind::UnknownBoundArray:
			throw InternalError("MSVC name mangling: unknown-bound array cannot appear in a mangled type");
		case DeclaratorComponentKind::Function: {
			// The Function component is the callable itself. The components after
			// it are its return wrappers, which the signature's structured return
			// type carries, so encode the signature and stop iterating.
			if (!normalized.has_function_signature()) {
				throw InternalError("MSVC name mangling: ordered callable declarator is not materialized");
			}
			if (index == 0) {
				// A bare function type, matching the flat Function encoding.
				output += "$$A6";
			} else {
				output += '6';
			}
			appendMsvcFunctionSignatureTypeCode(output, normalized.function_signature());
			return;
		}
		case DeclaratorComponentKind::MemberObjectPointer:
		case DeclaratorComponentKind::MemberFunctionPointer: {
			if (index + 1 != components.size() &&
				component.kind != DeclaratorComponentKind::MemberFunctionPointer) {
				throw InternalError("MSVC name mangling: ordered member object pointer is not innermost");
			}
			if (component.cv_qualifier == CVQualifier::None) {
				output += 'P';
			} else if (component.cv_qualifier == CVQualifier::Const) {
				output += 'Q';
			} else if (component.cv_qualifier == CVQualifier::Volatile) {
				output += 'R';
			} else if (component.cv_qualifier == CVQualifier::ConstVolatile) {
				output += 'S';
			} else {
				throw InternalError("MSVC name mangling: invalid ordered member pointer qualifier");
			}
			if (component.kind == DeclaratorComponentKind::MemberObjectPointer) {
				output += "EQ";
				if (!tryAppendMsvcOrderedMemberPointerOwnerNestedName(output, component, normalized)) {
					throw InternalError("MSVC name mangling: ordered member pointer missing declaring class");
				}
				output += "@@";
				TypeSpecifierNode member_type = normalized;
				member_type.clear_declarator_shape();
				member_type.clear_member_class_identity();
				if (member_type.category() == TypeCategory::MemberObjectPointer) {
					if (!member_type.has_member_object_pointee()) {
						throw InternalError("MSVC name mangling: ordered member object pointer missing underlying member type");
					}
					member_type = member_type.member_object_pointee();
				}
				appendTypeCode(output, member_type);
				return;
			}
			if (!normalized.has_function_signature()) {
				throw InternalError("MSVC name mangling: ordered member function pointer missing function signature");
			}
			output += '8';
			if (!tryAppendMsvcOrderedMemberPointerOwnerNestedName(output, component, normalized)) {
				throw InternalError("MSVC name mangling: ordered member pointer missing declaring class");
			}
			output += "@@";
			const FunctionSignature& signature = normalized.function_signature();
			appendMsvcMemberFunctionPointerQualifierCode(output, signature);
			TypeSpecifierNode return_type =
				buildFunctionSignatureReturnTypeForMangling(signature);
			return_type = applyOrderedReturnComponentsForMangling(
				return_type, components.subspan(index + 1));
			appendTypeCode(output, return_type);
			// Match free-function signature termination: empty params are XZ, not X@Z.
			if (signature.parameter_type_indices.empty()) {
				output += 'X';
			} else {
				for (const TypeIndex parameter_type : signature.parameter_type_indices) {
					TypeSpecifierNode parameter_spec(resolveTypeAliasIndex(parameter_type),
						TypeQualifier::None, 0, Token{}, CVQualifier::None);
					appendTypeCode(output, parameter_spec.adjusted_function_parameter_type());
				}
				output += '@';
			}
			output += signature.is_noexcept ? "_E" : "Z";
			return;
		}
		}
	}

	TypeSpecifierNode base = normalized;
	base.clear_declarator_shape();
	appendTypeCode(output, base);
}

// Generate MSVC type code for mangling
// Works with both std::string and StringBuilder
template <typename OutputType>
void appendTypeCode(OutputType& output, const TypeSpecifierNode& type_node) {
	TypeSpecifierNode normalized_type = normalizeTypeSpecifierForMangling(type_node);
	(void)tryMaterializeFlatCallableForMangling(normalized_type);
	const TypeSpecifierNode& normalized = normalized_type;
	if (normalized.has_ordered_declarator()) {
		appendMsvcOrderedDeclaratorTypeCode(output, normalized);
		return;
	}
	const bool is_member_object_pointer_like =
		normalized.has_member_class() &&
		!normalized.has_function_signature() &&
		(normalized.category() == TypeCategory::MemberObjectPointer ||
		 !normalized.legacy_declarator_pointer_wrappers().empty());

	// Handle references - MSVC uses different prefixes for lvalue vs rvalue references
	// Format: [AE|$$QE][A|B|C|D] where A/B/C/D are CV-qualifiers on the REFERENCED type
	if (normalized.category() != TypeCategory::Function &&
		normalized.is_lvalue_reference()) {
		output += "AE";
		appendCVQualifier(output, normalized.cv_qualifier());
	} else if (normalized.category() != TypeCategory::Function &&
			   normalized.is_rvalue_reference()) {
		output += "$$QE";
		appendCVQualifier(output, normalized.cv_qualifier());
	}

	// Add pointer prefix for each level of indirection with CV-qualifiers
	// MSVC format: [P|Q|R|S][E][A|B|C|D] where:
	//   P = pointer, Q = const pointer, R = volatile pointer, S = const volatile pointer
	//   E = 64-bit (always E for x64)
	//   A = no CV-quals on pointee, B = const pointee, C = volatile pointee, D = const volatile pointee
	const auto ptr_levels = normalized.legacy_declarator_pointer_wrappers();
	const size_t ordinary_pointer_level_count =
		is_member_object_pointer_like && !ptr_levels.empty()
			? ptr_levels.size() - 1
			: ptr_levels.size();
	for (size_t i = 0; i < ordinary_pointer_level_count; ++i) {
		const auto& ptr_level = ptr_levels[i];

		// Pointer CV-qualifiers (on the pointer itself)
		if (ptr_level.cv_qualifier == CVQualifier::None) {
			output += "PE";
		} else if (ptr_level.cv_qualifier == CVQualifier::Const) {
			output += "QE";
		} else if (ptr_level.cv_qualifier == CVQualifier::Volatile) {
			output += "RE";
		} else if (ptr_level.cv_qualifier == CVQualifier::ConstVolatile) {
			output += "SE";
		}

		// Pointee CV-qualifiers (on what the pointer points to)
		// For the last pointer level, use the base type's CV-qualifier
		// For intermediate levels, get CV from the next pointer level
		CVQualifier pointee_cv = (i == ordinary_pointer_level_count - 1)
									 ? normalized.cv_qualifier()
									 : ptr_levels[i + 1].cv_qualifier;

		appendCVQualifier(output, pointee_cv);
	}

	if (is_member_object_pointer_like) {
		output += "PEQ";
		if (!tryAppendMsvcMemberPointerOwnerNestedName(
				output,
				normalized.has_member_class_entity() ? normalized.member_class_entity() : EntityId{},
				normalized.has_member_class_type_id() ? normalized.member_class_type_id() : TypeId{},
				normalized)) {
			throw InternalError("MSVC name mangling: member object pointer missing declaring class");
		}
		output += "@@";

		TypeSpecifierNode member_type =
			normalized.without_innermost_legacy_pointer_wrapper();
		member_type.set_reference_qualifier(ReferenceQualifier::None);
		member_type.set_member_class_name(StringHandle{});
		if (member_type.category() == TypeCategory::MemberObjectPointer) {
			// Cast/NTTP rewrites flatten the pointee category. The parser keeps
			// the pre-rewrite pointee specifier; encode it instead of failing.
			if (!member_type.has_member_object_pointee()) {
				throw InternalError("MSVC name mangling: member object pointer missing underlying member type");
			}
			member_type = member_type.member_object_pointee();
		}
		appendTypeCode(output, member_type);
		return;
	}

	// Add base type code
	switch (normalized.category()) {
	case TypeCategory::Void:
		output += 'X';
		break;
	case TypeCategory::Bool:
		output += "_N";
		break;  // bool
	case TypeCategory::Char:
		output += 'D';
		break;   // char
	case TypeCategory::UnsignedChar:
		output += 'E';
		break;  // unsigned char
	case TypeCategory::WChar:
		output += "_W";
		break;  // wchar_t (MSVC native type)
	case TypeCategory::Char8:
		output += "_Q";
		break;  // char8_t (C++20)
	case TypeCategory::Char16:
		output += "_S";
		break;  // char16_t
	case TypeCategory::Char32:
		output += "_U";
		break;  // char32_t
	case TypeCategory::Short:
		output += 'F';
		break;  // short
	case TypeCategory::UnsignedShort:
		output += 'G';
		break;  // unsigned short
	case TypeCategory::Int:
		output += 'H';
		break;	   // int
	case TypeCategory::UnsignedInt:
		output += 'I';
		break;  // unsigned int
	case TypeCategory::Long:
		output += 'J';
		break;   // long
	case TypeCategory::UnsignedLong:
		output += 'K';
		break;  // unsigned long
	case TypeCategory::LongLong:
		output += "_J";
		break;  // long long
	case TypeCategory::UnsignedLongLong:
		output += "_K";
		break;  // unsigned long long
	case TypeCategory::Float:
		output += 'M';
		break;  // float
	case TypeCategory::Double:
		output += 'N';
		break;  // double
	case TypeCategory::LongDouble:
		output += 'O';
		break;  // long double
	case TypeCategory::Struct:
	case TypeCategory::UserDefined:
	case TypeCategory::TypeAlias:
	case TypeCategory::Enum: {
			// Struct/class types use format: V<name>@@ (V for class/struct)
			// Enum types use format: W4<name>@@
			// TypeAlias mangles the same as UserDefined (resolved struct/class reference)
			// Get the type name from the global type registry
		if (normalized.type_index().index() >= getTypeInfoCount()) {
			throw InternalError("MSVC name mangling: unknown struct/enum type index — cannot generate valid symbol");
		}
		const TypeInfo& type_info = getTypeInfo(normalized.type_index());
		if (normalized.category() == TypeCategory::Enum) {
			output += "W4";
		} else {
			output += 'V';
		}
		output += StringTable::getStringView(type_info.name());
		output += "@@";
		break;
	}
	case TypeCategory::Function: {
		if (!normalized.has_function_signature()) {
			throw InternalError(
				"MSVC name mangling: Function type missing function signature");
		}
		if (normalized.is_lvalue_reference()) {
			output += 'A';
		} else if (normalized.is_rvalue_reference()) {
			output += "$$Q";
		} else {
			output += "$$A";
		}
		output += '6';
		appendMsvcFunctionSignatureTypeCode(
			output, normalized.function_signature());
		break;
	}
	case TypeCategory::FunctionPointer: {
		output += "P6";
		if (!normalized.has_function_signature()) {
			throw InternalError("MSVC name mangling: FunctionPointer type missing function signature — cannot generate valid symbol");
		}
		appendMsvcFunctionSignatureTypeCode(
			output, normalized.function_signature());
		break;
	}
	case TypeCategory::MemberFunctionPointer: {
		if (!normalized.has_function_signature()) {
			throw InternalError("MSVC name mangling: MemberFunctionPointer type missing function signature — cannot generate valid symbol");
		}

		const FunctionSignature& sig = normalized.function_signature();
		output += "P8";
		if (!tryAppendMsvcMemberPointerOwnerNestedName(
				output,
				normalized.has_member_class_entity() ? normalized.member_class_entity() : EntityId{},
				normalized.has_member_class_type_id() ? normalized.member_class_type_id() : TypeId{},
				normalized)) {
			StringBuilder message;
			message.append("MSVC name mangling: member function pointer missing declaring class; type=")
				.append(normalized.getReadableString())
				.append(", token=")
				.append(normalized.token().value())
				.append(", has_sig=1")
				.append(", has_member_class=")
				.append(normalized.has_member_class() ? "1" : "0");
			message.append(", sig.class_name=")
				.append(sig.class_name.isValid() ? sig.class_name.view() : "<none>");
			throw InternalError(std::string(message.commit()));
		}
		output += "@@";
		appendMsvcMemberFunctionPointerQualifierCode(output, sig);

		TypeSpecifierNode ret_spec = buildFunctionSignatureReturnTypeForMangling(sig);
		appendTypeCode(output, ret_spec);
		// Match free-function signature termination: empty params are XZ, not X@Z.
		if (sig.parameter_type_indices.empty()) {
			output += 'X';
		} else {
			for (const TypeIndex& pt : sig.parameter_type_indices) {
				TypeSpecifierNode param_spec(resolveTypeAliasIndex(pt), TypeQualifier::None, 0, Token{}, CVQualifier::None);
				appendTypeCode(output, param_spec.adjusted_function_parameter_type());
			}
			output += '@';
		}
		output += sig.is_noexcept ? "_E" : "Z";
		break;
	}
	case TypeCategory::Nullptr:
			// nullptr_t — encode as void pointer best-effort
		output += "$$T";
		break;
	case TypeCategory::Auto:
	case TypeCategory::DeclTypeAuto:
		throw CompileError("MSVC name mangling: unresolved 'auto' type reached mangling");
	default:
		throw InternalError("MSVC name mangling: unknown type — cannot generate valid symbol");
	}
}

template <typename OutputType>
inline bool tryAppendMsvcBuiltinTypeCode(OutputType& output, TypeCategory category) {
	switch (category) {
	case TypeCategory::Void: output += 'X'; return true;
	case TypeCategory::Bool: output += "_N"; return true;
	case TypeCategory::Char: output += 'D'; return true;
	case TypeCategory::UnsignedChar: output += 'E'; return true;
	case TypeCategory::WChar: output += "_W"; return true;
	case TypeCategory::Char8: output += "_Q"; return true;
	case TypeCategory::Char16: output += "_S"; return true;
	case TypeCategory::Char32: output += "_U"; return true;
	case TypeCategory::Short: output += 'F'; return true;
	case TypeCategory::UnsignedShort: output += 'G'; return true;
	case TypeCategory::Int: output += 'H'; return true;
	case TypeCategory::UnsignedInt: output += 'I'; return true;
	case TypeCategory::Long: output += 'J'; return true;
	case TypeCategory::UnsignedLong: output += 'K'; return true;
	case TypeCategory::LongLong: output += "_J"; return true;
	case TypeCategory::UnsignedLongLong: output += "_K"; return true;
	case TypeCategory::Float: output += 'M'; return true;
	case TypeCategory::Double: output += 'N'; return true;
	case TypeCategory::LongDouble: output += 'O'; return true;
	default: return false;
	}
}

template <typename OutputType>
inline void appendMsvcTemplateArgCode(OutputType& output, const TypeInfo::TemplateArgInfo& arg) {
	if (arg.is_value) {
		output += "$0";
		appendMsvcNumber(output, arg.intValue());
		return;
	}
	if (arg.is_template_template_arg) {
		throw InternalError("MSVC name mangling: template-template arguments are not encoded yet");
	}
	const TypeCategory category = arg.category();
	if (arg.pointer_depth == 0 && arg.ref_qualifier == ReferenceQualifier::None &&
		!arg.is_array && arg.ordered_declarator.empty() && arg.cv_qualifier == CVQualifier::None &&
		tryAppendMsvcBuiltinTypeCode(output, category)) {
		return;
	}
	if ((category == TypeCategory::Struct || category == TypeCategory::UserDefined ||
		 category == TypeCategory::TypeAlias || category == TypeCategory::Enum) &&
		arg.type_index.is_valid() && arg.type_index.index() < getTypeInfoCount() &&
		arg.pointer_depth == 0 && arg.ref_qualifier == ReferenceQualifier::None &&
		!arg.is_array && arg.ordered_declarator.empty()) {
		const TypeInfo& arg_type = getTypeInfo(arg.type_index);
		if (category == TypeCategory::Enum) {
			output += "W4";
		} else if (category == TypeCategory::Struct) {
			output += 'U';
		} else {
			output += 'V';
		}
		appendMsvcPublishedClassNestedName(output, arg_type);
		output += "@@";
		return;
	}
	TypeSpecifierNode type_spec(
		arg.type_index.is_valid() ? arg.type_index : nativeTypeIndex(category),
		TypeQualifier::None,
		0,
		Token{},
		arg.cv_qualifier);
	type_spec.set_type_index(arg.type_index.is_valid() ? arg.type_index : nativeTypeIndex(category));
	for (size_t i = 0; i < arg.pointer_depth; ++i) {
		CVQualifier cv = i < arg.pointer_cv_qualifiers.size()
			? arg.pointer_cv_qualifiers[i]
			: CVQualifier::None;
		type_spec.add_pointer_level(cv);
	}
	type_spec.set_reference_qualifier(arg.ref_qualifier);
	if (!arg.ordered_declarator.empty()) {
		type_spec.set_ordered_declarator(arg.ordered_declarator);
	}
	if (arg.member_class_name.isValid()) {
		type_spec.set_member_class_name(arg.member_class_name);
	}
	if (arg.function_signature().has_value()) {
		type_spec.set_function_signature(*arg.function_signature());
	}
	appendTypeCode(output, type_spec);
}

template <typename OutputType>
void appendParameterTypeCode(OutputType& output, const TypeSpecifierNode& type_node) {
	// MSVC retains top-level pointer cv in its decorated parameter spelling.
	// Ordered declarators must therefore reach the encoder before the legacy
	// C++ parameter adjustment clears that component.
	if (type_node.has_ordered_declarator()) {
		appendTypeCode(output, type_node);
		return;
	}
	appendTypeCode(output, type_node.adjusted_function_parameter_type());
}

inline void appendMsvcFunctionParameterListTerminator(
	StringBuilder& output,
	size_t parameter_count,
	bool is_variadic) {
	if (is_variadic) {
		output.append("ZZ");
		return;
	}
	if (parameter_count != 0) {
		output.append('@');
	}
	output.append('Z');
}

// ============================================================================
// Itanium C++ ABI Substitution Support (Itanium C++ ABI §5.1.8)
// ============================================================================

// Concept to detect output types that support Itanium substitution tracking.
// Types satisfying this concept must implement tryEmitSubstitution and addSubstitution.
// Note: addSubstitution takes std::string (by value) so that callers can move strings in.
// The concept tests with a std::string lvalue to match that signature.
template <typename T>
concept ItaniumSubsAware = requires(T& t, std::string_view sv, std::string s) {
	{ t.tryEmitSubstitution(sv) } -> std::same_as<bool>;
	{ t.hasSubstitution(sv) } -> std::same_as<bool>;
	t.addSubstitution(std::move(s));
};

// Compute the "substitution key" for a qualified type name.
// This is the encoding WITHOUT N...E wrapping (used as the key in the substitution table).
// Per Itanium ABI: substitution candidates are stored as prefixes (without the outer N...E).
//   - Single-component, not std: "7MyClass"
//   - std::X (two-component starting with std): "St7MyClass"
//   - Multi-component non-std: "3foo7MyClass" (no N...E)
inline std::string computeItaniumTypeSubstitutionKey(std::string_view qualified_name) {
	// Build the key on-the-fly without a fixed-size component limit.
	// The key is the encoding WITHOUT N...E wrapping — see comment above.
	std::string key;
	size_t start = 0;
	while (start < qualified_name.size()) {
		size_t end = qualified_name.find("::", start);
		if (end == std::string_view::npos)
			end = qualified_name.size();
		std::string_view comp = qualified_name.substr(start, end - start);
		if (comp == "std") {
			key += "St";
		} else if (comp.empty()) {
			key += "12_GLOBAL__N_1";
		} else {
			key += std::to_string(comp.size());
			key += comp;
		}
		start = (end == qualified_name.size()) ? end : end + 2;
	}
	return key;
}

// Register every component prefix of a qualified type name as a substitution candidate.
// Per Itanium C++ ABI §5.1.8, when a new N...E name is encoded for the first time, each
// prefix of that name (except the predefined "St" abbreviation) is added to the user table.
// For "A::B::C" this adds: "1A", "1A1B", "1A1B1C".
// For "std::vector" this adds: "St6vector" (prefix "St" is predefined, not added).
// OutputType must satisfy ItaniumSubsAware (has addSubstitution).
template <typename OutputType>
inline void addItaniumTypeSubstitutionPrefixes(OutputType& output, std::string_view qualified_name) {
	std::string accumulated;
	size_t start = 0;
	while (start < qualified_name.size()) {
		size_t end = qualified_name.find("::", start);
		if (end == std::string_view::npos)
			end = qualified_name.size();
		std::string_view comp = qualified_name.substr(start, end - start);
		if (comp == "std") {
			// "St" is predefined — do NOT add to user table, but track in accumulated prefix.
			accumulated += "St";
		} else if (comp.empty()) {
			accumulated += "12_GLOBAL__N_1";
			output.addSubstitution(accumulated);
		} else {
			accumulated += std::to_string(comp.size());
			accumulated += comp;
			output.addSubstitution(accumulated);
		}
		start = (end == qualified_name.size()) ? end : end + 2;
	}
}

// Itanium mangling context that wraps a StringBuilder and tracks substitution candidates.
// Used in generateMangledName for the Itanium path to emit correct S_/S0_/... back-references.
class ItaniumManglingCtx {
public:
	explicit ItaniumManglingCtx(StringBuilder& sb) : sb_(sb) {}
	void setNamespacePath(std::span<const std::string_view> namespace_path) {
		namespace_path_ = namespace_path;
	}
	std::span<const std::string_view> namespacePath() const {
		return namespace_path_;
	}

	// Forward all output operators to the underlying StringBuilder
	ItaniumManglingCtx& operator+=(std::string_view sv) { sb_.append(sv); return *this; }
	ItaniumManglingCtx& operator+=(char c)              { sb_.append(c);  return *this; }
	ItaniumManglingCtx& operator+=(int64_t v)           { sb_.append(v);  return *this; }
	ItaniumManglingCtx& operator+=(uint64_t v)          { sb_.append(v);  return *this; }

	// Try to emit a back-reference for `key` if it is in the substitution table.
	// Returns true and emits S_/S0_/.../Sn_ if found; returns false otherwise.
	// Encoding per Itanium C++ ABI §5.1.8:
	//   index 0 -> "S_"
	//   index 1 -> "S0_"  (seq-id = 0)
	//   index 2 -> "S1_"  (seq-id = 1)
	//   ...
	//   index 10 -> "S9_"
	//   index 11 -> "SA_"
	//   ...
	//   index 36 -> "SZ_"
	//   index 37 -> "S10_" (seq-id = 10 in base-36, i.e. "10")
	// seq-id = i - 1, encoded in base-36 (digits 0-9 then A-Z), most-significant digit first.
	bool tryEmitSubstitution(std::string_view key) {
		for (size_t i = 0; i < subs_.size(); ++i) {
			if (subs_[i] == key) {
				sb_.append('S');
				if (i > 0) {
					// seq-id = i - 1, encode in base-36 (0-9, A-Z) with most-significant first.
					// Build digits into a small buffer in reverse order, then emit forward.
					size_t n = i - 1;
					char buf[16];
					int len = 0;
					do {
						size_t digit = n % 36;
						buf[len++] = (digit < 10)
							? static_cast<char>('0' + digit)
							: static_cast<char>('A' + (digit - 10));
						n /= 36;
					} while (n > 0);
					// Emit most-significant digit first
					for (int j = len - 1; j >= 0; --j) {
						sb_.append(buf[j]);
					}
				}
				sb_.append('_');
				return true;
			}
		}
		return false;
	}

	bool hasSubstitution(std::string_view key) const {
		return std::find(subs_.begin(), subs_.end(), key) != subs_.end();
	}

	// Add a new substitution candidate. Duplicates are silently ignored.
	void addSubstitution(std::string key) {
		for (const auto& s : subs_) {
			if (s == key) return;
		}
		subs_.push_back(std::move(key));
	}

	// A function owned by a template instantiation keeps its legacy owner
	// spelling, so parameter names must stay on the same unmigrated path.
	void setEnclosingOwnerIsTemplateInstantiation(bool value) { enclosing_owner_is_template_instantiation_ = value; }
	bool enclosingOwnerIsTemplateInstantiation() const { return enclosing_owner_is_template_instantiation_; }

	// A name that encodes an anonymous namespace is translation-unit local. The
	// encoder records it here rather than letting the object writer look for the
	// `12_GLOBAL__N_1` component, which a source identifier can also contain.
	void noteAnonymousNamespaceComponent() { has_anonymous_namespace_component_ = true; }
	bool hasAnonymousNamespaceComponent() const { return has_anonymous_namespace_component_; }

private:
	StringBuilder& sb_;
	std::vector<std::string> subs_;
	std::span<const std::string_view> namespace_path_;
	bool enclosing_owner_is_template_instantiation_ = false;
	bool has_anonymous_namespace_component_ = false;
};

// Set while an encoder writes an anonymous-namespace component into any output,
// including the plain builders that do not track substitutions. Function-name
// builders that commit without a mangling context reset it on entry and read it
// on commit; the context-based paths use their own per-name flag.
inline bool& itaniumAnonymousNamespaceComponentSignal() {
	static thread_local bool emitted = false;
	return emitted;
}

// Name builders that can target either the substitution-tracking context or a
// plain key builder report an anonymous namespace to both.
template <typename OutputType>
inline void noteItaniumAnonymousNamespaceComponent(OutputType& output) {
	itaniumAnonymousNamespaceComponentSignal() = true;
	if constexpr (requires { output.noteAnonymousNamespaceComponent(); }) {
		output.noteAnonymousNamespaceComponent();
	}
}

// Mangled function names whose encoding carries an anonymous-namespace
// component, registered by the mangler when it commits the name.
inline std::unordered_set<StringHandle>& translationUnitLocalMangledNames() {
	static std::unordered_set<StringHandle> names;
	return names;
}

inline void registerTranslationUnitLocalMangledName(std::string_view name) {
	if (name.empty()) {
		return;
	}
	translationUnitLocalMangledNames().insert(StringTable::getOrInternStringHandle(name));
}

inline bool isTranslationUnitLocalMangledName(std::string_view name) {
	return translationUnitLocalMangledNames().contains(StringTable::getOrInternStringHandle(name));
}

// Commit a plain-builder Itanium function name, recording it as
// translation-unit local when its encoding emitted an anonymous namespace.
inline MangledName commitItaniumPlainFunctionMangledName(StringBuilder& builder) {
	const MangledName name(builder.commit());
	if (itaniumAnonymousNamespaceComponentSignal()) {
		registerTranslationUnitLocalMangledName(name.view());
	}
	itaniumAnonymousNamespaceComponentSignal() = false;
	return name;
}

// Commit a function symbol name and record it as translation-unit local when the
// encoder emitted an anonymous-namespace component.
inline MangledName commitItaniumFunctionMangledName(StringBuilder& builder, const ItaniumManglingCtx& context) {
	const MangledName name(builder.commit());
	if (context.hasAnonymousNamespaceComponent()) {
		registerTranslationUnitLocalMangledName(name.view());
	}
	return name;
}

inline bool isTemplateInstantiationOwner(StringHandle struct_name, std::span<const std::string_view> namespace_path) {
	if (!struct_name.isValid()) {
		return false;
	}
	if (const TypeInfo* owner = findTypeByName(struct_name); owner != nullptr && owner->isTemplateInstantiation()) {
		return true;
	}
	if (namespace_path.empty()) {
		return false;
	}
	const TypeInfo* qualified_owner = findTypeByName(buildQualifiedNameFromStrings(namespace_path, struct_name));
	return qualified_owner != nullptr && qualified_owner->isTemplateInstantiation();
}

template <typename OutputType>
inline void setItaniumEnclosingOwnerFlag(OutputType& output, StringHandle struct_name, std::span<const std::string_view> namespace_path) {
	if constexpr (requires(OutputType& candidate) { candidate.setEnclosingOwnerIsTemplateInstantiation(true); }) {
		output.setEnclosingOwnerIsTemplateInstantiation(isTemplateInstantiationOwner(struct_name, namespace_path));
	}
}

inline std::string_view getQualifiedTypeInfoName(const TypeInfo& type_info) {
	const std::string_view type_name = StringTable::getStringView(type_info.name());
	if (type_name.find("::") != std::string_view::npos ||
		!type_info.namespaceHandle().isValid() ||
		type_info.namespaceHandle().isGlobal()) {
		return type_name;
	}
	return gNamespaceRegistry.buildQualifiedIdentifier(
		type_info.namespaceHandle(), type_info.name()).view();
}

inline bool hasAnonymousNamespaceComponent(NamespaceHandle namespace_handle);

inline void appendItaniumNameComponentReversed(StringBuilder& output, std::string_view component) {
	for (size_t index = component.size(); index > 0; --index) {
		output.append(component[index - 1]);
	}
}

// Rebuild a nominal name from its published namespace owner and declaration
// owner chain. Entity names are read only after their EntityId selects them;
// StringHandle spellings never decide which owner is part of the name.
inline std::optional<StringHandle> tryBuildItaniumQualifiedTypeInfoNameFromPublishedOwner(const TypeInfo& type_info) {
	if (type_info.isTemplateInstantiation()) {
		return std::nullopt;
	}
	FrontendContext& frontend = requireFrontendContext();
	DeclarationBuilder& declarations = frontend.declarationBuilder();
	EntityId entity{};
	uint8_t expected_leaf_kind = static_cast<uint8_t>(DeclKind::Class);
	std::string_view trailing_template_name;
	OwnerId owner_id{};
	if (const StructTypeInfo* struct_info = type_info.getStructInfo();
		struct_info != nullptr && struct_info->declaration_node != nullptr) {
		const StructDeclarationNode& declaration = *struct_info->declaration_node;
		if (declaration.has_canonical_specialization_owner()) {
			return std::nullopt;
		}
		if (declaration.has_template_decl_id()) {
			const std::optional<OwnerId> template_owner =
				frontend.templateDecls().primaryClassTemplateOwner(declaration.template_decl_id());
			if (!template_owner.has_value()) {
				return std::nullopt;
			}
			owner_id = *template_owner;
			trailing_template_name = StringTable::getStringView(declaration.name());
			if (trailing_template_name.empty() || trailing_template_name.find("::") != std::string_view::npos) {
				return std::nullopt;
			}
			if (isClassOwnedOwnerId(owner_id)) {
				entity = classEntityFromOwnerId(owner_id);
			}
		} else if (declaration.has_entity_id()) {
			entity = declaration.entity_id();
		} else {
			return std::nullopt;
		}
	} else if (const EnumTypeInfo* enum_info = type_info.getEnumInfo();
		enum_info != nullptr && enum_info->declaration_node != nullptr && enum_info->declaration_node->has_entity_id()) {
		entity = enum_info->declaration_node->entity_id();
		expected_leaf_kind = static_cast<uint8_t>(DeclKind::Enum);
	} else {
		return std::nullopt;
	}

	const EntityId first_owner_entity = entity;
	const size_t entity_count = declarations.entityCount();
	size_t remaining_entities = entity_count;
	bool is_leaf = true;
	while (entity) {
		if (entity.value > entity_count) {
			return std::nullopt;
		}
		if (remaining_entities == 0) {
			throw InternalError("Itanium TypeInfo owner chain contains a declaration cycle");
		}
		--remaining_entities;
		const EntityRecord& record = declarations.entity(entity);
		if (record.kind != (is_leaf ? expected_leaf_kind : static_cast<uint8_t>(DeclKind::Class))) {
			return std::nullopt;
		}
		const std::string_view component = StringTable::getStringView(record.name);
		if (component.empty() || component.find("::") != std::string_view::npos) {
			return std::nullopt;
		}
		owner_id = record.owner_id;
		if (!isClassOwnedOwnerId(owner_id)) {
			break;
		}
		entity = classEntityFromOwnerId(owner_id);
		is_leaf = false;
	}
	if (!owner_id || isClassOrTemplateOwnedOwnerId(owner_id) || isLocalScopeOwnedOwnerId(owner_id)) {
		return std::nullopt;
	}
	if (owner_id.value - 1u >= gNamespaceRegistry.currentSize()) {
		return std::nullopt;
	}
	const NamespaceHandle namespace_handle = namespaceHandleFromOwnerId(owner_id);
	const NamespaceHandle type_namespace = type_info.namespaceHandle();
	if (!namespace_handle.isValid() || (type_namespace.isValid() && type_namespace != namespace_handle) ||
		!hasAnonymousNamespaceComponent(namespace_handle)) {
		return std::nullopt;
	}

	// Emit leaf-to-root components in reverse so owner ordering needs no worklist.
	StringBuilder qualified_name;
	bool has_component = false;
	if (!trailing_template_name.empty()) {
		appendItaniumNameComponentReversed(qualified_name, trailing_template_name);
		has_component = true;
	}
	EntityId owner_entity = first_owner_entity;
	remaining_entities = entity_count;
	while (owner_entity) {
		if (owner_entity.value > entity_count) {
			qualified_name.reset();
			return std::nullopt;
		}
		if (remaining_entities == 0) {
			throw InternalError("Itanium TypeInfo owner chain contains a declaration cycle");
		}
		--remaining_entities;
		const EntityRecord& record = declarations.entity(owner_entity);
		if (has_component) {
			qualified_name.append("::");
		}
		appendItaniumNameComponentReversed(qualified_name, StringTable::getStringView(record.name));
		has_component = true;
		const OwnerId current_owner = record.owner_id;
		if (!isClassOwnedOwnerId(current_owner)) {
			break;
		}
		owner_entity = classEntityFromOwnerId(current_owner);
	}
	if (!has_component) {
		qualified_name.reset();
		return std::nullopt;
	}
	qualified_name.append("::");
	appendItaniumNameComponentReversed(qualified_name, gNamespaceRegistry.getQualifiedName(namespace_handle));
	qualified_name.reverseCharactersInPlace();
	const StringHandle interned_name = StringTable::getOrInternStringHandle(qualified_name.preview());
	qualified_name.reset();
	return interned_name;
}

inline std::string_view getItaniumQualifiedTypeInfoName(const TypeInfo& type_info) {
	const NamespaceHandle ns = type_info.namespaceHandle();
	if (hasAnonymousNamespaceComponent(ns)) {
		if (const std::optional<StringHandle> qualified_name =
				tryBuildItaniumQualifiedTypeInfoNameFromPublishedOwner(type_info);
			qualified_name.has_value()) {
			return StringTable::getStringView(*qualified_name);
		}
		if (gNamespaceRegistry.getName(ns).empty() && gNamespaceRegistry.getParent(ns).isGlobal() &&
			!type_info.isTemplateInstantiation()) {
			// These legacy TypeInfo names omit an anonymous-only namespace path.
			// Keep that compatibility spelling when no declaration owner chain is published.
			return gNamespaceRegistry.buildQualifiedIdentifier(ns, type_info.name()).view();
		}
	}
	return getQualifiedTypeInfoName(type_info);
}

// Recover the declaration namespace from a spelling path. An unresolved or
// anonymous component fails closed so mangling never guesses an owner.
inline NamespaceHandle buildNamespaceHandleFromViews(std::span<const std::string_view> namespace_path) {
	NamespaceHandle current = NamespaceRegistry::GLOBAL_NAMESPACE;
	for (const std::string_view component : namespace_path) {
		if (component.empty()) {
			return NamespaceHandle{};
		}
		current = gNamespaceRegistry.lookupNamespace(current, StringTable::getOrInternStringHandle(component));
		if (!current.isValid()) {
			return NamespaceHandle{};
		}
	}
	return current;
}

inline const TypeInfo* tryGetFunctionTemplateOwnerInfo(StringHandle struct_name) {
	if (!struct_name.isValid()) {
		return nullptr;
	}
	const auto found = getTypesByNameMap().find(struct_name);
	return found == getTypesByNameMap().end() || found->second == nullptr ? nullptr : found->second;
}

// Class and template-owned owners come from the published declaration, never
// from the owner's spelling. An unmaterialized owner has no identity here.
inline std::optional<OwnerId> tryGetFunctionTemplateOwnerId(const TypeInfo& owner_info) {
	const StructTypeInfo* const struct_info = owner_info.getStructInfo();
	if (struct_info == nullptr || struct_info->declaration_node == nullptr) {
		return std::nullopt;
	}
	const StructDeclarationNode& declaration = *struct_info->declaration_node;
	if (declaration.has_entity_id()) {
		return ownerIdFromClassEntity(declaration.entity_id());
	}
	if (declaration.has_template_decl_id()) {
		return ownerIdFromTemplateDecl(declaration.template_decl_id());
	}
	if (declaration.has_canonical_specialization_owner()) {
		return ownerIdFromTemplateDecl(declaration.canonical_specialization_owner_template_decl_id());
	}
	return std::nullopt;
}

// Static-ness is a property of the published primary, not of the call site.
// Redeclarations share one TemplateDeclId, so any anchored node carrying that
// id answers the member-function class code.
inline bool publishedFunctionTemplateIsStatic(TemplateDeclId id, StringHandle name) {
	const std::vector<ASTNode>* const entries = gTemplateRegistry.lookupAllTemplates(name);
	if (entries == nullptr) {
		return false;
	}
	for (const ASTNode& entry : *entries) {
		if (!entry.is<TemplateFunctionDeclarationNode>()) {
			continue;
		}
		const TemplateFunctionDeclarationNode& primary = entry.as<TemplateFunctionDeclarationNode>();
		if (!primary.has_template_decl_id() || primary.template_decl_id() != id) {
			continue;
		}
		if (primary.function_decl_node().is_static()) {
			return true;
		}
	}
	return false;
}

inline std::string_view resolveItaniumMemberPointerClassName(StringHandle class_name) {
	if (!class_name.isValid()) {
		return {};
	}
	auto type_it = getTypesByNameMap().find(class_name);
	if (type_it == getTypesByNameMap().end() || type_it->second == nullptr) {
		return class_name.view();
	}
	const TypeInfo& type_info = *type_it->second;
	if (type_info.isTypeAlias()) {
		const ResolvedAliasTypeInfo resolved = resolveAliasTypeInfo(
			type_info.registeredTypeIndex().withCategory(type_info.typeEnum()));
		if (resolved.terminal_type_info != nullptr) {
			return getItaniumQualifiedTypeInfoName(*resolved.terminal_type_info);
		}
	}
	return getItaniumQualifiedTypeInfoName(type_info);
}

inline StringHandle tryResolveItaniumMemberPointerClassInNamespace(
	std::span<const std::string_view> namespace_path,
	StringHandle class_name) {
	if (!class_name.isValid() ||
		StringTable::getStringView(class_name).find("::") != std::string_view::npos) {
		return {};
	}
	for (size_t namespace_count = namespace_path.size(); namespace_count != 0; --namespace_count) {
		StringBuilder qualified_name;
		bool has_namespace_component = false;
		for (size_t index = 0; index < namespace_count; ++index) {
			if (namespace_path[index].empty()) {
				continue;
			}
			if (has_namespace_component) {
				qualified_name.append("::");
			}
			qualified_name.append(namespace_path[index]);
			has_namespace_component = true;
		}
		if (!has_namespace_component) {
			(void)qualified_name.commit();
			continue;
		}
		qualified_name.append("::").append(class_name.view());
		const StringHandle candidate =
			StringTable::getOrInternStringHandle(qualified_name.commit());
		const auto type_it = getTypesByNameMap().find(candidate);
		if (type_it != getTypesByNameMap().end() && type_it->second != nullptr) {
			return candidate;
		}
	}
	return {};
}

template <typename OutputType>
inline std::string_view getItaniumMemberPointerClassName(
	const OutputType& output,
	const TypeSpecifierNode& type_node) {
	if (type_node.has_member_class_entity()) {
		if constexpr (requires { output.namespacePath(); }) {
			const StringHandle namespace_class =
				tryResolveItaniumMemberPointerClassInNamespace(
					output.namespacePath(),
					type_node.member_class_name());
			if (namespace_class.isValid()) {
				return resolveItaniumMemberPointerClassName(namespace_class);
			}
		}
		if (const TypeInfo* type_info =
				tryFindTypeInfoByEntityId(type_node.member_class_entity())) {
			return getItaniumQualifiedTypeInfoName(*type_info);
		}
	}
	if (type_node.has_member_class()) {
		if constexpr (requires { output.namespacePath(); }) {
			const StringHandle namespace_class =
				tryResolveItaniumMemberPointerClassInNamespace(
					output.namespacePath(), type_node.member_class_name());
			if (namespace_class.isValid()) {
				return resolveItaniumMemberPointerClassName(namespace_class);
			}
		}
		return resolveItaniumMemberPointerClassName(type_node.member_class_name());
	}
	if (type_node.has_function_signature()) {
		return resolveItaniumMemberPointerClassName(
			type_node.function_signature().class_name);
	}
	return {};
}

template <typename OutputType>
inline std::string_view getItaniumOrderedMemberPointerClassName(
	const OutputType& output,
	const DeclaratorComponent& component,
	const TypeSpecifierNode& type_node) {
	if (component.kind == DeclaratorComponentKind::MemberObjectPointer ||
		component.kind == DeclaratorComponentKind::MemberFunctionPointer) {
		if (const TypeInfo* owner_info = tryResolvePublishedMemberPointerOwnerTypeInfo(
				component.memberOwnerEntity(),
				component.memberOwnerType(),
				type_node)) {
			return getItaniumQualifiedTypeInfoName(*owner_info);
		}
	}
	return getItaniumMemberPointerClassName(output, type_node);
}

enum class ItaniumTemplateIdNesting : uint8_t { Inferred, Nested };

// Emit the components of a multi-component qualified name inside an N...E
// nested-name; the caller owns the 'N', the trailing 'E' and any template
// arguments. The longest prefix already in the substitution table is emitted
// once as a back-reference and the remaining components are appended literally:
// every shorter prefix is already contained in the longer one, so emitting each
// match in turn repeats the shared components and produces a name that does not
// demangle (`a::b::Owner` would become `NS_S0_5OwnerE` rather than `NS0_5OwnerE`).
// Every appended prefix is registered per §5.1.8; the complete name stays the
// caller's own key so it is never registered twice. Components and their prefix
// lengths live on the mangling stack; the longest-prefix search is a linear scan
// per prefix, which is negligible for the handful of components a source name has.
template <typename OutputType>
inline void appendItaniumNestedNameComponents(OutputType& output, std::string_view qualified_name) {
	TemplateVector<std::string_view, 4> components;
	size_t start = 0;
	while (start < qualified_name.size()) {
		size_t end = qualified_name.find("::", start);
		if (end == std::string_view::npos) {
			end = qualified_name.size();
		}
		components.push_back(qualified_name.substr(start, end - start));
		start = (end == qualified_name.size()) ? end : end + 2;
	}
	if (components.size() < 2) {
		appendItaniumQualifiedTypeName(output, qualified_name);
		return;
	}
	// One buffer holds every prefix; prefix_lengths[i] is the length of the
	// encoding of components[0..i], so each component's encoding is the suffix
	// added since the previous prefix.
	std::string accumulated;
	TemplateVector<size_t, 4> prefix_lengths;
	for (const std::string_view component : components) {
		if (component == "std") {
			accumulated += "St";
		} else {
			StringBuilder component_builder(gTemporaryChunkedStringAllocator);
			if (component.empty()) {
				component_builder.append("12_GLOBAL__N_1");
				noteItaniumAnonymousNamespaceComponent(output);
			} else {
				component_builder.append(static_cast<uint64_t>(component.size())).append(component);
			}
			accumulated += component_builder.preview();
			component_builder.reset();
		}
		prefix_lengths.push_back(accumulated.size());
	}
	const auto prefix = [&](size_t index) -> std::string_view {
		return std::string_view(accumulated).substr(0, prefix_lengths[index]);
	};
	size_t first_literal = 0;
	for (size_t length = components.size() - 1; length > 0; --length) {
		if (output.hasSubstitution(prefix(length - 1))) {
			first_literal = length;
			break;
		}
	}
	if (first_literal > 0) {
		output.tryEmitSubstitution(prefix(first_literal - 1));
	}
	for (size_t index = first_literal; index < components.size(); ++index) {
		const size_t prefix_size = index == 0 ? 0 : prefix_lengths[index - 1];
		output += std::string_view(accumulated).substr(prefix_size, prefix_lengths[index] - prefix_size);
		if (!(index == 0 && components.front() == "std")) {
			output.addSubstitution(std::string(prefix(index)));
		}
	}
}

// Encode an Itanium template-id name (primary name plus <template-args>) with
// substitution compression. A repeated full specialization is replaced by one
// back-reference; a repeated primary prefix keeps the N...E wrapper and emits
// the back-reference for the prefix before the argument list. A function
// template-id registers its prefix only.
template <typename OutputType, typename AppendArgs>
inline void appendItaniumTemplateIdName(OutputType& output, std::string_view qualified_name, std::optional<std::string_view> full_key, AppendArgs&& append_args,
	ItaniumTemplateIdNesting nesting) {
	const bool force_nested = nesting == ItaniumTemplateIdNesting::Nested;
	if constexpr (!ItaniumSubsAware<OutputType>) {
		if (force_nested) {
			output += 'N';
		}
		appendItaniumQualifiedTypeName(output, qualified_name);
		append_args(output);
		if (force_nested) {
			output += 'E';
		}
	} else {
		if (!force_nested && full_key && output.tryEmitSubstitution(*full_key)) {
			return;
		}
		const size_t first_separator = qualified_name.find("::");
		const size_t next_separator = first_separator == std::string_view::npos
			? std::string_view::npos
			: qualified_name.find("::", first_separator + 2);
		const bool nested = force_nested || (first_separator != std::string_view::npos &&
			!(first_separator == 3 && qualified_name.starts_with("std::") && next_separator == std::string_view::npos));
		const std::string prefix_key = computeItaniumTypeSubstitutionKey(qualified_name);
		if (nested) {
			output += 'N';
		}
		if (output.tryEmitSubstitution(prefix_key)) {
			append_args(output);
			output += 'E';
			if (full_key) {
				output.addSubstitution(std::string(*full_key));
			}
			return;
		}
		if (!nested) {
			appendItaniumQualifiedTypeName(output, qualified_name);
			output.addSubstitution(prefix_key);
			append_args(output);
			if (full_key) {
				output.addSubstitution(std::string(*full_key));
			}
			return;
		}
		appendItaniumNestedNameComponents(output, qualified_name);
		append_args(output);
		output += 'E';
		if (full_key) {
			output.addSubstitution(std::string(*full_key));
		}
	}
}

template <typename OutputType>
inline void appendItaniumTypeNameWithSubstitution(
	OutputType& output,
	std::string_view qualified_name) {
	if constexpr (!ItaniumSubsAware<OutputType>) {
		appendItaniumQualifiedTypeName(output, qualified_name);
	} else {
		const std::string substitution_key =
			computeItaniumTypeSubstitutionKey(qualified_name);
		if (output.tryEmitSubstitution(substitution_key)) {
			return;
		}

		std::vector<std::string_view> components;
		size_t start = 0;
		while (start < qualified_name.size()) {
			size_t end = qualified_name.find("::", start);
			if (end == std::string_view::npos) {
				end = qualified_name.size();
			}
			components.push_back(qualified_name.substr(start, end - start));
			start = (end == qualified_name.size()) ? end : end + 2;
		}
		if (components.size() == 1) {
			appendItaniumQualifiedTypeName(output, qualified_name);
			if (components.front() != "std") {
				output.addSubstitution(substitution_key);
			}
			return;
		}
		if (components.size() == 2 && components.front() == "std") {
			appendItaniumQualifiedTypeName(output, qualified_name);
			output.addSubstitution(substitution_key);
			return;
		}

		output += 'N';
		appendItaniumNestedNameComponents(output, qualified_name);
		output += 'E';
		output.addSubstitution(substitution_key);
	}
}

template <typename OutputType>
inline void appendItaniumFunctionTypeCodeBody(
	OutputType& output,
	const FunctionSignature& signature) {
	appendItaniumMemberFunctionTypeQualifiers(output, signature);
	output += 'F';
	appendItaniumTypeCode(
		output, buildFunctionSignatureReturnTypeForMangling(signature), false);
	if (signature.hasStructuredTypes()) {
		if (signature.parameter_types().empty()) {
			output += 'v';
		} else {
			for (const FunctionType& parameter_type : signature.parameter_types()) {
				appendItaniumTypeCode(
					output,
					buildFunctionTypeComponentForMangling(parameter_type)
						.adjusted_function_parameter_type(),
					false);
			}
		}
	} else if (signature.parameter_type_indices.empty()) {
		output += 'v';
	} else {
		for (const TypeIndex parameter_type : signature.parameter_type_indices) {
			TypeSpecifierNode parameter_spec(
				resolveTypeAliasIndex(parameter_type),
				TypeQualifier::None,
				0,
				Token{},
				CVQualifier::None);
			appendItaniumTypeCode(output, parameter_spec, false);
		}
	}
	if (signature.is_variadic) {
		output += 'z';
	}
	if (signature.function_reference_qualifier == ReferenceQualifier::LValueReference) {
		output += 'R';
	} else if (signature.function_reference_qualifier == ReferenceQualifier::RValueReference) {
		output += 'O';
	}
	output += 'E';
}

template <typename OutputType>
inline void appendItaniumFunctionTypeCode(
	OutputType& output,
	const FunctionSignature& signature) {
	StringBuilder key_builder;
	appendItaniumFunctionTypeCodeBody(key_builder, signature);
	std::string substitution_key(key_builder.commit());
	if constexpr (ItaniumSubsAware<OutputType>) {
		if (output.tryEmitSubstitution(substitution_key)) {
			return;
		}
	}
	appendItaniumFunctionTypeCodeBody(output, signature);
	if constexpr (ItaniumSubsAware<OutputType>) {
		output.addSubstitution(std::move(substitution_key));
	}
}

template <typename OutputType>
inline void appendItaniumMemberFunctionPointerTypeCode(
	OutputType& output,
	std::string_view class_name,
	const FunctionSignature& signature) {
	StringBuilder key_builder;
	key_builder += 'M';
	appendItaniumQualifiedTypeName(key_builder, class_name);
	appendItaniumFunctionTypeCode(key_builder, signature);
	std::string substitution_key(key_builder.commit());
	if constexpr (ItaniumSubsAware<OutputType>) {
		if (output.tryEmitSubstitution(substitution_key)) {
			return;
		}
	}
	output += 'M';
	appendItaniumTypeNameWithSubstitution(output, class_name);
	appendItaniumFunctionTypeCode(output, signature);
	if constexpr (ItaniumSubsAware<OutputType>) {
		output.addSubstitution(std::move(substitution_key));
	}
}

template <typename OutputType>
inline bool appendItaniumMemberPointerTypeCode(
	OutputType& output,
	const FlashCpp::NonTypeValueIdentity& identity) {
	if (!identity.member_class_name.isValid()) {
		return false;
	}
	if (identity.valueTypeCategory() == TypeCategory::MemberFunctionPointer &&
		identity.function_signature.has_value()) {
		appendItaniumMemberFunctionPointerTypeCode(
			output,
			resolveItaniumMemberPointerClassName(identity.member_class_name),
			*identity.function_signature);
		return true;
	}
	output += 'M';
	appendItaniumTypeNameWithSubstitution(
		output,
		resolveItaniumMemberPointerClassName(identity.member_class_name));
	if (identity.valueTypeCategory() == TypeCategory::MemberObjectPointer) {
		const StructMember* member = tryResolveMemberObjectPointerMember(identity);
		if (member == nullptr) {
			return false;
		}
		const TypeSpecifierNode member_type =
			typeSpecifierFromStructMemberProjection(*member);
		appendItaniumTypeCode(output, member_type, false);
		return true;
	}
	return false;
}

// Pre-populate the substitution table for a member function from its class context.
// Per Itanium C++ ABI §5.1.8, each prefix of the nested name (up to but NOT including
// the function name itself) is a substitution candidate.  Predefined substitutions like
// "St" (std::) are NOT added to the user table.
//
// Examples:
//   namespace_path=["std"], struct_name="type_info" -> adds "St9type_info" as S_
//   namespace_path=["foo"], struct_name="Bar"       -> adds "3foo" as S_, "3foo3Bar" as S0_
//   namespace_path=[],      struct_name="Foo"       -> adds "3Foo" as S_
inline void populateSubstitutionsFromClassContext(
	ItaniumManglingCtx& ctx,
	StringHandle struct_name,
	std::span<const std::string_view> namespace_path) {
	std::string accumulated;
	std::string_view struct_name_sv = StringTable::getStringView(struct_name);

	for (const auto& ns : namespace_path) {
		if (ns == "std") {
			// "St" is predefined — do NOT add to user table, but include in accumulated prefix
			accumulated += "St";
		} else if (ns.empty()) {
			accumulated += "12_GLOBAL__N_1";
			ctx.addSubstitution(accumulated);
		} else {
			accumulated += std::to_string(ns.size());
			accumulated += ns;
			ctx.addSubstitution(accumulated);
		}
	}

	// Process struct name components (may contain "::" for nested classes)
	size_t start = 0;
	while (start < struct_name_sv.size()) {
		size_t end = struct_name_sv.find("::", start);
		if (end == std::string_view::npos)
			end = struct_name_sv.size();
		std::string_view component = struct_name_sv.substr(start, end - start);
		if (!component.empty()) {
			if (component == "std") {
				// "St" is predefined — do not add to user table
				accumulated += "St";
			} else {
				accumulated += std::to_string(component.size());
				accumulated += component;
				// Add after each class component (these ARE user substitution candidates)
				ctx.addSubstitution(accumulated);
			}
		}
		start = (end == struct_name_sv.size()) ? end : end + 2;
	}
}

// ============================================================================
// Itanium C++ ABI Name Mangling Helpers
// ============================================================================

// Append Itanium-style type encoding for basic types
// Reference: https://itanium-cxx-abi.github.io/cxx-abi/abi.html#mangling-type
inline void appendItaniumCVQualifier(auto& output, CVQualifier cv) {
	if (!isValidCVQualifier(cv)) {
		throw InternalError("Itanium name mangling: invalid type qualifier");
	}
	if (hasCVQualifier(cv, CVQualifier::Volatile)) {
		output += 'V';
	}
	if (hasCVQualifier(cv, CVQualifier::Const)) {
		output += 'K';
	}
}

// Encode the qualified name of a canonical class or enum type. The published
// TypeInfo is the ABI name authority, so member-pointer owners and parameters
// encode exactly like the same type in a function symbol.
template <typename OutputType>
inline void appendCanonicalItaniumTypeName(OutputType& output, CanonicalTypeTable& table, TypeId type) {
	const CanonicalTypeKind kind = table.node(type).kind;
	const TypeInfo* type_info = nullptr;
	if (kind == CanonicalTypeKind::Enum) {
		type_info = tryFindTypeInfoByEntityId(table.enumEntity(type));
	} else if (isCanonicalClassTypeKind(kind)) {
		type_info = tryFindPublishedClassTypeInfoForCanonicalOwner(table, type);
	}
	if (type_info == nullptr) {
		throw InternalError("Itanium name mangling: canonical type has no published nominal name");
	}
	appendItaniumTypeNameWithSubstitution(output, getItaniumQualifiedTypeInfoName(*type_info));
}

template <typename OutputType>
inline void appendCanonicalItaniumTypeCode(OutputType& output, CanonicalTypeTable& table, TypeId type);

template <typename OutputType>
inline void appendCanonicalItaniumTypeCodeWithSubstitution(OutputType& output, CanonicalTypeTable& table, TypeId type);

// The primary declaration stays available even when a specialization has no
// completed TypeInfo, as for owners materialized only through an alias target.
inline std::string_view tryGetClassTemplateDeclarationName(TemplateDeclId primary_decl) {
	const std::optional<ASTNode> pattern = requireFrontendContext().templateDecls().primaryClassTemplatePattern(primary_decl);
	if (!pattern.has_value() || !pattern->is<TemplateClassDeclarationNode>()) {
		return {};
	}
	const std::string_view declared = StringTable::getStringView(pattern->as<TemplateClassDeclarationNode>().class_decl_node().name());
	const size_t separator = declared.rfind("::");
	const std::string_view primary = declared.substr(separator == std::string_view::npos ? 0 : separator + 2);
	if (!isSimplePublishedName(primary)) {
		return {};
	}
	return primary;
}

// The primary declaration publishes both ABI name components. Reading them
// directly avoids importing every TypeInfo row to recover a specialization's
// name, which made deep constructor-owner argument chains materialize eagerly.
struct CanonicalTemplatePrimaryComponents {
	std::string_view name;
	NamespaceHandle ns;
};

inline CanonicalTemplatePrimaryComponents tryGetCanonicalTemplatePrimaryComponents(TemplateDeclId primary_decl) {
	const std::optional<ASTNode> pattern = requireFrontendContext().templateDecls().primaryClassTemplatePattern(primary_decl);
	if (!pattern.has_value() || !pattern->is<TemplateClassDeclarationNode>()) {
		return {};
	}
	std::optional<OwnerId> owner = requireFrontendContext().templateDecls().primaryClassTemplateOwner(primary_decl);
	const std::string_view name = tryGetClassTemplateDeclarationName(primary_decl);
	if (name.empty() || !owner.has_value()) {
		return {};
	}
	return {name, namespaceHandleFromOwnerId(*owner)};
}

inline std::string_view tryGetCanonicalTemplatePrimaryName(CanonicalTypeTable& table, TypeId specialization) {
	if (const std::string_view declared = tryGetClassTemplateDeclarationName(table.templateSpecializationDecl(specialization)); !declared.empty()) {
		return declared;
	}
	return tryGetPublishedSimpleTemplatePrimaryName(table, specialization);
}

// Some owners are instantiated only through a member alias target and never
// receive a completed layout TypeInfo. Their canonical identity still has a
// published TypeInfo row; match it by imported TypeId and use that row's
// namespace without ever reading an instantiation-name spelling.
inline const TypeInfo* tryFindPublishedCanonicalClassTypeInfo(CanonicalTypeTable& table, TypeId type) {
	if (const TypeInfo* const with_layout = tryFindPublishedClassTypeInfoForCanonicalOwner(table, type); with_layout != nullptr) {
		return with_layout;
	}
	for (size_t slot = 1; slot < getTypeInfoCount(); ++slot) {
		const TypeInfo* const type_info = tryGetTypeInfo(TypeIndex{slot});
		if (type_info == nullptr) {
			continue;
		}
		CanonicalTypeTransaction transaction(table);
		const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, *type_info);
		if (imported.status == CanonicalTypeImportStatus::Supported && imported.type == type) {
			transaction.commit();
			return type_info;
		}
	}
	return nullptr;
}

// A plain class owner contributes one literal nested-name component and ends
// the owner chain. Its EntityId must resolve to a published simple class name.
inline std::string_view tryGetSimpleAbiRecordName(CanonicalTypeTable& table, TypeId record) {
	const CanonicalTypeKind kind = table.node(record).kind;
	EntityId entity{};
	if (kind == CanonicalTypeKind::Record) {
		entity = table.recordEntity(record);
	}
	const TypeInfo* type_info = entity ? tryFindTypeInfoByEntityId(entity) : nullptr;
	if (type_info == nullptr) {
		type_info = tryFindPublishedCanonicalClassTypeInfo(table, record);
	}
	if (type_info == nullptr) {
		return {};
	}
	const std::string_view qualified = StringTable::getStringView(type_info->name());
	const size_t separator = qualified.rfind("::");
	const std::string_view name = qualified.substr(separator == std::string_view::npos ? 0 : separator + 2);
	if (!isSimplePublishedName(name)) {
		return {};
	}
	return name;
}

inline bool isOrdinaryAbiFunctionName(std::string_view name) {
	return !name.empty() && name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == std::string_view::npos;
}

inline bool isSimpleTemplateCallback(CanonicalTypeTable& table, TypeId function) {
	const CanonicalTypeNode node = table.node(function);
	if (node.kind != CanonicalTypeKind::Function || node.qualifiers != CVQualifier::None ||
		hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::VariadicFunction) ||
		hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::FunctionLValueRef) ||
		hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::FunctionRValueRef)) {
		return false;
	}
	const auto convention = static_cast<CanonicalCallingConvention>(node.builtin);
	if (convention != CanonicalCallingConvention::Default && convention != CanonicalCallingConvention::Cdecl) {
		return false;
	}
	for (TypeId link = table.functionParameters(function); link; link = table.functionParameterNext(link)) {
		if (table.node(table.functionParameterType(link)).kind != CanonicalTypeKind::Builtin) {
			return false;
		}
	}
	return true;
}

struct TemplateAddressTarget {
	NamespaceHandle ns;
	StringHandle name;
	TypeId declaring_class;
	TypeId function;
	CVQualifier object_cv = CVQualifier::None;
};

// The stored value describes the source expression. A concrete template
// parameter can require a different class, even for an unadjusted source.
inline std::optional<NamespaceHandle> tryGetTemplateRecordNamespace(CanonicalTypeTable& table, TypeId owner) {
	if (!owner || table.node(owner).kind != CanonicalTypeKind::Record) {
		return std::nullopt;
	}
	const EntityId entity = table.recordEntity(owner);
	const auto& declarations = requireFrontendContext().declarationBuilder();
	if (!entity || entity.value > declarations.entityCount()) {
		return std::nullopt;
	}
	const auto& declaration = declarations.entity(entity);
	const NamespaceHandle ns = namespaceHandleFromOwnerId(declaration.owner_id);
	if (declaration.kind != static_cast<uint8_t>(DeclKind::Class) || !ns.isValid() || tryGetSimpleAbiRecordName(table, owner).empty()) {
		return std::nullopt;
	}
	return ns;
}

inline std::optional<TemplateAddressTarget> tryGetTemplateMemberAddressTarget(CanonicalTypeTable& table, const CanonicalTypeNode& value) {
	const bool method = value.kind == CanonicalTypeKind::MemberFunctionPointerValue;
	const TypeId owner = method ? unpackMemberFunctionPointerValueDeclaringClass(value.array_extent)
		: unpackMemberObjectPointerValueDeclaringClass(value.array_extent);
	// A conversion between declaring and destination classes needs an ABI adjustment path.
	const auto ns = tryGetTemplateRecordNamespace(table, owner);
	if (!ns || table.memberPointerOwner(value.child) != owner) {
		return std::nullopt;
	}
	const StructTypeInfo* record = tryResolveCanonicalMemberPointerOwnerRecord(table, owner);
	if (record == nullptr || !record->layout_is_complete) {
		return std::nullopt;
	}
	const TypeId pointee = table.memberPointerPointee(value.child);
	if (method) {
		const uint16_t ordinal = unpackMemberFunctionPointerValueOrdinal(value.array_extent);
		if (ordinal >= record->member_functions.size() || !table.hasMemberFunctionSignatures(owner) || ordinal >= table.memberFunctionSignatureCount(owner) ||
			table.memberFunctionSignatureAt(owner, ordinal) != pointee || !isSimpleTemplateCallback(table, pointee)) {
			return std::nullopt;
		}
		const StringHandle name = record->member_functions[ordinal].getName();
		if (!isOrdinaryAbiFunctionName(name.view())) {
			return std::nullopt;
		}
		return TemplateAddressTarget{*ns, name, owner, pointee};
	}
	const uint16_t ordinal = unpackMemberObjectPointerValueOrdinal(value.array_extent);
	if (ordinal >= record->members.size() || !table.hasRecordFieldSchema(owner) || table.recordMemberAt(owner, ordinal).type != pointee) {
		return std::nullopt;
	}
	const StringHandle name = record->members[ordinal].getName();
	if (!isSimplePublishedName(name.view())) {
		return std::nullopt;
	}
	return TemplateAddressTarget{*ns, name, owner, {}};
}

inline std::optional<TemplateAddressTarget> tryGetTemplateAddressTarget(CanonicalTypeTable& table, const CanonicalTypeNode& value) {
	if (value.kind == CanonicalTypeKind::MemberObjectPointerValue || value.kind == CanonicalTypeKind::MemberFunctionPointerValue) {
		return tryGetTemplateMemberAddressTarget(table, value);
	}
	EntityId target{};
	if (value.kind == CanonicalTypeKind::ObjectPointerValue && unpackObjectPointerValueOffset(value.array_extent) == 0) {
		target = unpackObjectPointerValueTarget(value.array_extent);
	} else if (value.kind == CanonicalTypeKind::FunctionPointerValue && value.array_extent <= UINT32_MAX) {
		target = EntityId{static_cast<uint32_t>(value.array_extent)};
	} else {
		return std::nullopt;
	}
	const DeclarationBuilder& declarations = requireFrontendContext().declarationBuilder();
	if (!target || target.value > declarations.entityCount()) {
		return std::nullopt;
	}
	const EntityRecord& entity = declarations.entity(target);
	const NamespaceHandle ns = namespaceHandleFromOwnerId(entity.owner_id);
	if (!ns.isValid() || !isSimplePublishedName(entity.name.view())) {
		return std::nullopt;
	}
	if (value.kind == CanonicalTypeKind::FunctionPointerValue) {
		if (entity.kind != static_cast<uint8_t>(DeclKind::Function) || (entity.flags & DeclarationFlags::IsStaticFunction) ||
			!isOrdinaryAbiFunctionName(entity.name.view()) || !isSimpleTemplateCallback(table, table.node(value.child).child)) {
			return std::nullopt;
		}
		return TemplateAddressTarget{ns, entity.name, {}, table.node(value.child).child};
	} else if (entity.kind != static_cast<uint8_t>(DeclKind::Variable) || !(entity.flags & DeclarationFlags::IsOrdinaryNamespaceObject)) {
		return std::nullopt;
	}
	const auto cv = (entity.flags & DeclarationFlags::IsVolatileObject) ? CVQualifier::Volatile : CVQualifier::None;
	return TemplateAddressTarget{ns, entity.name, {}, {}, cv};
}

inline bool isEncodableItaniumClassTemplateValue(CanonicalTypeTable& table, TypeId id) {
	const CanonicalTypeNode value = table.node(id);
	if (value.kind == CanonicalTypeKind::IntegralValue) {
		return value.child && table.node(value.child).kind == CanonicalTypeKind::Builtin;
	}
	if (value.kind == CanonicalTypeKind::NullPointerValue) {
		const auto pointer = table.node(value.child);
		if (pointer.kind == CanonicalTypeKind::MemberObjectPointer || pointer.kind == CanonicalTypeKind::MemberFunctionPointer) {
			const TypeId owner = table.memberPointerOwner(value.child);
			if (!tryGetTemplateRecordNamespace(table, owner)) {
				return false;
			}
		} else if (pointer.kind != CanonicalTypeKind::Pointer) {
			return false;
		}
		const auto pointee = table.node(pointer.child);
		if (pointee.kind == CanonicalTypeKind::Function) {
			return isSimpleTemplateCallback(table, pointer.child) && table.node(pointee.child).kind == CanonicalTypeKind::Builtin;
		}
		if (pointer.kind == CanonicalTypeKind::MemberObjectPointer) {
			return table.node(table.withoutTopLevelQualifiers(pointer.child)).kind == CanonicalTypeKind::Builtin;
		}
		// Validate the leaf only. The literal encoder needs the original type,
		// including cv on intermediate pointers, for substitutions.
		TypeId leaf = table.withoutTopLevelQualifiers(pointer.child);
		while (table.node(leaf).kind == CanonicalTypeKind::Pointer) {
			leaf = table.withoutTopLevelQualifiers(table.node(leaf).child);
		}
		return table.node(leaf).kind == CanonicalTypeKind::Builtin || tryGetTemplateRecordNamespace(table, leaf).has_value();
	}
	return tryGetTemplateAddressTarget(table, value).has_value();
}

// Published class-template or alias-template primary named by a
// template-template argument. Components are the root-to-leaf namespace or
// plain-class owner path; the primary spelling and MSVC tag are separate.
// A template-owned primary carries its canonical enclosing specialization on
// the argument link, so both encoders can rebuild the concrete outer arguments
// from published identity rather than spelling.
struct CanonicalTemplateTemplateArgumentName {
	std::vector<std::string_view> components;
	std::string_view template_name;
	TypeId owner_specialization{};
	char msvc_tag = 'U';
	bool is_alias_template = false;
};

inline bool tryAppendPublishedTemplateTemplateOwnerPath(OwnerId owner, std::vector<std::string_view>& components) {
	if (const NamespaceHandle ns = namespaceHandleFromOwnerId(owner); ns.isValid()) {
		if (hasAnonymousNamespaceComponent(ns)) {
			return false;
		}
		for (const std::string_view component : buildNamespacePathFromHandle(ns)) {
			if (!isAbiIdentifierComponent(component)) {
				return false;
			}
			components.push_back(component);
		}
		return true;
	}
	if (!isClassOwnedOwnerId(owner)) {
		return false;
	}
	const EntityId entity = classEntityFromOwnerId(owner);
	const DeclarationBuilder& declaration_builder = requireFrontendContext().declarationBuilder();
	if (!entity || entity.value > declaration_builder.entityCount()) {
		return false;
	}
	const TypeInfo* owner_info = tryFindTypeInfoByEntityId(entity);
	if (owner_info == nullptr || owner_info->isTemplateInstantiation() || owner_info->isDependentPlaceholder() ||
		owner_info->is_incomplete_instantiation_) {
		return false;
	}
	const StructTypeInfo* owner_struct = owner_info->getStructInfo();
	if (owner_struct == nullptr || !owner_struct->layout_is_complete || owner_struct->declaration_node == nullptr ||
		!owner_struct->declaration_node->has_entity_id() || owner_struct->declaration_node->entity_id() != entity) {
		return false;
	}
	const NamespaceHandle declared_namespace = owner_info->namespaceHandle().isValid()
		? owner_info->namespaceHandle() : owner_info->sourceNamespace();
	if (!declared_namespace.isValid() || hasAnonymousNamespaceComponent(declared_namespace) ||
		(owner_info->namespaceHandle().isValid() && hasAnonymousNamespaceComponent(owner_info->namespaceHandle())) ||
		(owner_info->sourceNamespace().isValid() && hasAnonymousNamespaceComponent(owner_info->sourceNamespace()))) {
		return false;
	}
	std::vector<std::string_view> class_components;
	EntityId current = entity;
	while (true) {
		if (!current || current.value > declaration_builder.entityCount()) {
			return false;
		}
		const EntityRecord& record = declaration_builder.entity(current);
		if (record.kind != static_cast<uint8_t>(DeclKind::Class)) {
			return false;
		}
		const std::string_view component = StringTable::getStringView(record.name);
		if (!isAbiIdentifierComponent(component)) {
			return false;
		}
		class_components.push_back(component);
		if (isClassOwnedOwnerId(record.owner_id)) {
			current = classEntityFromOwnerId(record.owner_id);
			continue;
		}
		const NamespaceHandle record_namespace = namespaceHandleFromOwnerId(record.owner_id);
		if (!record_namespace.isValid() || record_namespace != declared_namespace || hasAnonymousNamespaceComponent(record_namespace)) {
			return false;
		}
		for (const std::string_view namespace_component : buildNamespacePathFromHandle(record_namespace)) {
			if (!isAbiIdentifierComponent(namespace_component)) {
				return false;
			}
			components.push_back(namespace_component);
		}
		for (auto it = class_components.rbegin(); it != class_components.rend(); ++it) {
			components.push_back(*it);
		}
		return true;
	}
}

inline std::optional<CanonicalTemplateTemplateArgumentName> tryGetPublishedTemplateTemplateArgumentName(
	TemplateDeclId primary, TypeId owner_specialization) {
	if (!primary) {
		return std::nullopt;
	}
	const TemplateDeclTable& declarations = requireFrontendContext().templateDecls();
	OwnerId owner{};
	std::string_view template_name;
	CanonicalTemplateTemplateArgumentName result;
	if (const std::optional<OwnerId> class_owner = declarations.primaryClassTemplateOwner(primary); class_owner.has_value()) {
		const std::optional<ASTNode> pattern = declarations.primaryClassTemplatePattern(primary);
		if (!pattern.has_value() || !pattern->is<TemplateClassDeclarationNode>()) {
			return std::nullopt;
		}
		const TemplateClassDeclarationNode& template_decl = pattern->as<TemplateClassDeclarationNode>();
		if (!template_decl.has_template_decl_id() || template_decl.template_decl_id() != primary) {
			return std::nullopt;
		}
		owner = *class_owner;
		template_name = tryGetClassTemplateDeclarationName(primary);
		const StructDeclarationNode& class_decl = template_decl.class_decl_node();
		result.msvc_tag = class_decl.is_union() ? 'T' : (class_decl.is_class() ? 'V' : 'U');
	} else if (const std::optional<OwnerId> alias_owner = declarations.primaryAliasTemplateOwner(primary); alias_owner.has_value()) {
		const std::optional<ASTNode> pattern = declarations.primaryAliasPattern(primary);
		if (!pattern.has_value() || !pattern->is<TemplateAliasNode>()) {
			return std::nullopt;
		}
		const TemplateAliasNode& alias_decl = pattern->as<TemplateAliasNode>();
		if (!alias_decl.has_template_decl_id() || alias_decl.template_decl_id() != primary) {
			return std::nullopt;
		}
		owner = *alias_owner;
		template_name = alias_decl.alias_name();
		result.is_alias_template = true;
	} else {
		return std::nullopt;
	}
	if (!isAbiIdentifierComponent(template_name)) {
		return std::nullopt;
	}
	result.template_name = template_name;
	if (owner_specialization) {
		if (!isTemplateOwnedOwnerId(owner)) {
			return std::nullopt;
		}
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		const CanonicalTypeNode owner_node = table.node(owner_specialization);
		if (owner_node.kind != CanonicalTypeKind::TemplateSpecialization) {
			return std::nullopt;
		}
		if (table.templateSpecializationDecl(owner_specialization) != templateDeclFromOwnerId(owner)) {
			return std::nullopt;
		}
		result.owner_specialization = owner_specialization;
		return result;
	}
	if (!tryAppendPublishedTemplateTemplateOwnerPath(owner, result.components)) {
		return std::nullopt;
	}
	return result;
}

inline std::optional<StringHandle> tryGetPublishedTemplateTemplateArgumentQualifiedName(
	TemplateDeclId primary, TypeId owner_specialization) {
	// An owned primary has no spelling-only identity: dropping the concrete
	// outer arguments would collapse distinct specializations into one name.
	if (owner_specialization) {
		return std::nullopt;
	}
	const std::optional<CanonicalTemplateTemplateArgumentName> resolved =
		tryGetPublishedTemplateTemplateArgumentName(primary, owner_specialization);
	if (!resolved.has_value()) {
		return std::nullopt;
	}
	StringBuilder builder;
	for (const std::string_view component : resolved->components) {
		builder.append(component).append("::");
	}
	builder.append(resolved->template_name);
	return StringTable::getOrInternStringHandle(builder.commit());
}

inline bool tryBuildCanonicalItaniumOwnerChain(CanonicalTypeTable& table, TypeId owner, std::vector<TypeId>& chain);

// Namespace-scope and directly member-owned canonical class-template
// specializations are migrated here. Enclosing owners may be canonical
// specializations or published plain classes; unresolved, partial, or dependent
// shapes stay on their existing unmigrated spelling.
inline bool isMigratableItaniumSpecialization(CanonicalTypeTable& table, TypeId type) {
	std::vector<TypeId> pending;
	const auto validate_arguments = [&](TypeId specialization) {
		for (TypeId link = table.templateSpecializationArguments(specialization); link; link = table.templateArgumentNext(link)) {
			switch (table.templateArgumentKind(link)) {
			case CanonicalTemplateArgKind::Type: {
				const TypeId argument = table.templateArgumentType(link);
				if (table.node(argument).kind == CanonicalTypeKind::TemplateSpecialization) {
					pending.push_back(argument);
				}
				break;
			}
			case CanonicalTemplateArgKind::Value: {
				if (!isEncodableItaniumClassTemplateValue(table, table.templateArgumentValue(link))) {
					return false;
				}
				break;
			}
			case CanonicalTemplateArgKind::Template: {
				if (!tryGetPublishedTemplateTemplateArgumentName(table.templateArgumentTemplate(link),
				table.templateArgumentTemplateOwner(link)).has_value()) {
					return false;
				}
				break;
			}
			default:
				return false;
			}
		}
		return true;
	};
	pending.push_back(type);
	while (!pending.empty()) {
		const TypeId current = pending.back();
		pending.pop_back();
		if (table.node(current).kind != CanonicalTypeKind::TemplateSpecialization) {
			return false;
		}
		std::vector<TypeId> owner_chain;
		owner_chain.push_back(current);
		TypeId owner = table.templateSpecializationOwner(current);
		while (owner) {
			if (std::find(owner_chain.begin(), owner_chain.end(), owner) != owner_chain.end()) {
				return false;
			}
			owner_chain.push_back(owner);
			const CanonicalTypeKind owner_kind = table.node(owner).kind;
			if (owner_kind == CanonicalTypeKind::TemplateSpecialization) {
				if (tryGetCanonicalTemplatePrimaryName(table, owner).empty() || !validate_arguments(owner)) {
					return false;
				}
				owner = resolvePublishedCanonicalOwner(table, table.templateSpecializationOwner(owner));
				continue;
			}
			if ((owner_kind == CanonicalTypeKind::Record || owner_kind == CanonicalTypeKind::NestedRecord) && !tryGetSimpleAbiRecordName(table, owner).empty()) {
				break;
			}
			return false;
		}
		if (owner_chain.size() > 1 && tryGetCanonicalTemplatePrimaryName(table, current).empty()) {
			return false;
		}
		if (!validate_arguments(current)) {
			return false;
		}
	}
	return true;
}

// A template-owned argument can only be encoded when its concrete enclosing
// specialization has a fully published Itanium name chain. Validate it here so
// the encoder never has to fall back to an exception for an unpublishable owner.
inline bool canEncodeItaniumTemplateTemplateArgumentOwner(CanonicalTypeTable& table, TypeId arg_link) {
	const TypeId owner = table.templateArgumentTemplateOwner(arg_link);
	if (!owner) {
		return true;
	}
	std::vector<TypeId> chain;
	return tryBuildCanonicalItaniumOwnerChain(table, owner, chain);
}

// Gate for encoding one specialization node. Nested arguments are validated
// when the argument encoder reaches them, except template-owned arguments whose
// enclosing owner chain must already be known to be encodable.
inline bool isEncodableItaniumSpecializationNode(CanonicalTypeTable& table, TypeId type) {
	if (table.node(type).kind != CanonicalTypeKind::TemplateSpecialization) {
		return false;
	}
	if (table.templateSpecializationOwner(type)) {
		return isMigratableItaniumSpecialization(table, type);
	}
	if (tryGetCanonicalTemplatePrimaryName(table, type).empty()) {
		return false;
	}
	for (TypeId link = table.templateSpecializationArguments(type); link; link = table.templateArgumentNext(link)) {
		const CanonicalTemplateArgKind kind = table.templateArgumentKind(link);
		if (kind == CanonicalTemplateArgKind::Type) {
			if (table.hasDependentTypeComponents(table.templateArgumentType(link))) {
				return false;
			}
			continue;
		}
		if (kind == CanonicalTemplateArgKind::Template) {
			if (!canEncodeItaniumTemplateTemplateArgumentOwner(table, link) ||
				!tryGetPublishedTemplateTemplateArgumentName(table.templateArgumentTemplate(link),
					table.templateArgumentTemplateOwner(link)).has_value()) {
				return false;
			}
			continue;
		}
		if (kind != CanonicalTemplateArgKind::Value || !isEncodableItaniumClassTemplateValue(table, table.templateArgumentValue(link))) {
			return false;
		}
	}
	return true;
}

// A published nominal name is ABI-encodable only when every component is one
// source identifier or an anonymous namespace. Local classes publish a
// `$local$N::Name` lookup key and anonymous declarations publish a
// `__anonymous_*` synthetic name; neither is the source name the ABI requires,
// so both stay on the legacy symbol. An empty component is an anonymous
// namespace and encodes as `12_GLOBAL__N_1`.
inline bool isItaniumEncodableNominalName(std::string_view qualified_name) {
	if (qualified_name.empty()) {
		return false;
	}
	size_t start = 0;
	while (start < qualified_name.size()) {
		size_t end = qualified_name.find("::", start);
		if (end == std::string_view::npos) {
			end = qualified_name.size();
		}
		const std::string_view component = qualified_name.substr(start, end - start);
		if (!component.empty() && (!isSimplePublishedName(component) || component.starts_with("__anonymous_"))) {
			return false;
		}
		start = (end == qualified_name.size()) ? end : end + 2;
	}
	return true;
}

// A nominal declared in a function or block scope has no ABI name; its owner is
// tagged as a local scope rather than a namespace or class.
inline bool isItaniumLocalNominalEntity(EntityId entity) {
	if (!entity) {
		return false;
	}
	const DeclarationBuilder& builder = requireFrontendContext().declarationBuilder();
	if (entity.value > builder.entityCount()) {
		return false;
	}
	return isLocalScopeOwnedOwnerId(builder.entity(entity).owner_id);
}

// Fail-closed gate for the Itanium type encoder. A template argument or
// signature type may only be encoded when every canonical node it reaches has
// a published ABI spelling; otherwise the caller keeps the legacy symbol.
inline bool isItaniumEncodableCanonicalType(CanonicalTypeTable& table, TypeId type) {
	TemplateVector<TypeId, 8> pending;
	pending.push_back(type);
	TypeIdSet visited;
	while (!pending.empty()) {
		const TypeId current = pending.back();
		pending.pop_back();
		if (!visited.insert(current)) {
			continue;
		}
		const CanonicalTypeNode node = table.node(current);
		switch (node.kind) {
		case CanonicalTypeKind::Builtin:
		case CanonicalTypeKind::TemplateParameter:
			break;
		case CanonicalTypeKind::Qualified:
		case CanonicalTypeKind::Pointer:
		case CanonicalTypeKind::LValueReference:
		case CanonicalTypeKind::RValueReference:
		case CanonicalTypeKind::Array:
			pending.push_back(node.child);
			break;
		case CanonicalTypeKind::Function:
			if (hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::DependentNoexceptFunction)) {
				return false;
			}
			pending.push_back(node.child);
			for (TypeId link = table.functionParameters(current); link; link = table.functionParameterNext(link)) {
				pending.push_back(table.functionParameterType(link));
			}
			break;
		case CanonicalTypeKind::MemberObjectPointer:
		case CanonicalTypeKind::MemberFunctionPointer: {
			const TypeId owner = resolvePublishedCanonicalOwner(table, table.memberPointerOwner(current));
			if (!owner) {
				return false;
			}
			pending.push_back(owner);
			pending.push_back(node.child);
			break;
		}
		case CanonicalTypeKind::Record:
		case CanonicalTypeKind::NestedRecord: {
			const TypeInfo* record_info = tryFindPublishedClassTypeInfoForCanonicalOwner(table, current);
			const EntityId entity = node.kind == CanonicalTypeKind::Record ? table.recordEntity(current) : table.nestedRecordEntity(current);
			if (record_info == nullptr || isItaniumLocalNominalEntity(entity) ||
				!isItaniumEncodableNominalName(getItaniumQualifiedTypeInfoName(*record_info))) {
				return false;
			}
			break;
		}
		case CanonicalTypeKind::Enum: {
			const EntityId entity = table.enumEntity(current);
			const TypeInfo* enum_info = tryFindTypeInfoByEntityId(entity);
			if (enum_info == nullptr || !table.hasEnumLayout(entity) || isItaniumLocalNominalEntity(entity) ||
				!isItaniumEncodableNominalName(getItaniumQualifiedTypeInfoName(*enum_info))) {
				return false;
			}
			break;
		}
		case CanonicalTypeKind::TemplateSpecialization:
			if (!isEncodableItaniumSpecializationNode(table, current)) {
				return false;
			}
			for (TypeId link = table.templateSpecializationArguments(current); link; link = table.templateArgumentNext(link)) {
				if (table.templateArgumentKind(link) == CanonicalTemplateArgKind::Type) {
					pending.push_back(table.templateArgumentType(link));
				}
			}
			break;
		default:
			return false;
		}
	}
	return true;
}

// Recompose a deferred member-owned alias target from published declaration
// identity and concrete arguments. The enclosing template and every member
// segment name its primary TemplateDeclId; the owner and member argument lists
// stay separate. The result is canonical, not a spelling, and is published once
// at materialization so later consumers do not repeat this work.
inline std::optional<TypeId> importCanonicalDeferredAliasTarget(CanonicalTypeTable& table, const TemplateAliasNode& alias, OwnerId alias_owner,
	std::span<const TypeInfo::TemplateArgInfo> terminal_args) {
	if (!alias.is_deferred() || alias.targetMemberTemplateSegments().empty()) {
		return std::nullopt;
	}
	auto& declarations = requireFrontendContext().templateDecls();
	const StringHandle target_name = StringTable::getOrInternStringHandle(alias.target_template_name());
	OwnerId scope{};
	TypeId resolved;
	if (const std::optional<TemplateDeclId> nested_alias = declarations.findPrimaryAliasTemplate(alias_owner, target_name);
		nested_alias.has_value()) {
		// A nested alias target resolves through the canonical fact published by
		// the inner alias materialization; no owner spelling is recomposed here.
		TemplateVector<CanonicalTemplateArgument, 4> nested_arguments;
		nested_arguments.reserve(alias.target_template_args().size());
		for (const ASTNode& argument : alias.target_template_args()) {
			if (!argument.is<TypeSpecifierNode>()) {
				return std::nullopt;
			}
			const CanonicalTypeImport imported = importCanonicalType(table, argument.as<TypeSpecifierNode>());
			if (imported.status != CanonicalTypeImportStatus::Supported || table.hasDependentTypeComponents(imported.type)) {
				return std::nullopt;
			}
			nested_arguments.push_back(CanonicalTemplateArgument::makeType(imported.type));
		}
		const std::optional<TypeId> nested_target = declarations.canonicalAliasTarget(table.aliasTemplateSpecialization(*nested_alias, nested_arguments));
		if (!nested_target.has_value()) {
			return std::nullopt;
		}
		resolved = *nested_target;
		scope = ownerIdFromTemplateDecl(table.templateSpecializationDecl(resolved));
	} else {
		const std::optional<TemplateDeclId> owner_primary = declarations.findPrimaryClassTemplate(alias_owner, target_name);
		if (!owner_primary.has_value()) {
			return std::nullopt;
		}
		TemplateVector<CanonicalTemplateArgument, 4> owner_arguments;
		for (const ASTNode& argument : alias.target_template_args()) {
			if (!argument.is<TypeSpecifierNode>()) {
				return std::nullopt;
			}
			const CanonicalTypeImport imported = importCanonicalType(table, argument.as<TypeSpecifierNode>());
			if (imported.status != CanonicalTypeImportStatus::Supported || table.hasDependentTypeComponents(imported.type)) {
				return std::nullopt;
			}
			owner_arguments.push_back(CanonicalTemplateArgument::makeType(imported.type));
		}
		scope = ownerIdFromTemplateDecl(*owner_primary);
		resolved = table.templateSpecialization(*owner_primary, owner_arguments);
	}
	const auto& segments = alias.targetMemberTemplateSegments();
	for (size_t index = 0; index < segments.size(); ++index) {
		const std::optional<TemplateDeclId> member_primary = declarations.findPrimaryClassTemplate(scope, segments[index].name);
		if (!member_primary.has_value()) {
			return std::nullopt;
		}
		const std::optional<OwnerId> member_owner = declarations.primaryClassTemplateOwner(*member_primary);
		if (!member_owner.has_value() || member_owner->value != scope.value) {
			return std::nullopt;
		}
		TemplateVector<CanonicalTemplateArgument, 4> arguments;
		if (index + 1 == segments.size()) {
			for (const TypeInfo::TemplateArgInfo& argument : terminal_args) {
				const CanonicalTypeImport imported = importCanonicalTemplateTypeArgumentDirect(table, argument);
				if (imported.status != CanonicalTypeImportStatus::Supported || table.hasDependentTypeComponents(imported.type)) {
					return std::nullopt;
				}
				arguments.push_back(CanonicalTemplateArgument::makeType(imported.type));
			}
		} else {
			for (const ASTNode& argument : segments[index].template_args) {
				if (!argument.is<TypeSpecifierNode>()) {
					return std::nullopt;
				}
				const CanonicalTypeImport imported = importCanonicalType(table, argument.as<TypeSpecifierNode>());
				if (imported.status != CanonicalTypeImportStatus::Supported || table.hasDependentTypeComponents(imported.type)) {
					return std::nullopt;
				}
				arguments.push_back(CanonicalTemplateArgument::makeType(imported.type));
			}
		}
		resolved = table.memberTemplateSpecialization(*member_primary, resolved, arguments);
		scope = ownerIdFromTemplateDecl(*member_primary);
	}
	if (table.node(resolved).kind != CanonicalTypeKind::TemplateSpecialization || table.hasDependentTypeComponents(resolved)) {
		return std::nullopt;
	}
	return resolved;
}

// A TypeInfo that an alias materialization resolved can import with only its
// terminal arguments, losing the enclosing owner. Its published target is the
// complete canonical fact; redirect to it instead of encoding the partial row.
inline TypeId resolvePublishedCanonicalTarget(TypeId imported) {
	return resolvePublishedCanonicalOwner(requireFrontendContext().canonicalTypes(), imported);
}

// A deferred alias materialization publishes the canonical specialization it
// resolved to. Mangling reads that published fact from the alias specialization
// TypeId instead of recomposing the target from declaration spelling and the
// type-name map. Aliases without a published, migratable target stay unresolved
// and keep their existing unmigrated path.
inline std::optional<TypeId> tryResolveAliasedMemberSpecialization(CanonicalTypeTable& table, const TypeSpecifierNode& syntax, const TypeInfo& type_info) {
	if (syntax.token().value().empty()) {
		return std::nullopt;
	}
	const NamespaceHandle ns = type_info.namespaceHandle().isValid() ? type_info.namespaceHandle() : type_info.sourceNamespace();
	if (!ns.isValid()) {
		return std::nullopt;
	}
	const StringHandle alias_name = StringTable::getOrInternStringHandle(syntax.token().value());
	NamespaceHandle alias_ns = ns;
	std::optional<TemplateDeclId> alias_decl;
	while (alias_ns.isValid()) {
		alias_decl = requireFrontendContext().templateDecls().findPrimaryAliasTemplate(ownerIdFromNamespaceHandle(alias_ns), alias_name);
		if (alias_decl.has_value()) {
			break;
		}
		if (alias_ns.isGlobal()) {
			break;
		}
		alias_ns = gNamespaceRegistry.getParent(alias_ns);
	}
	if (!alias_decl.has_value()) {
		return std::nullopt;
	}
	const std::optional<ASTNode> alias_pattern = requireFrontendContext().templateDecls().primaryAliasPattern(*alias_decl);
	if (!alias_pattern.has_value() || !alias_pattern->is<TemplateAliasNode>()) {
		return std::nullopt;
	}
	const TemplateAliasNode& alias = alias_pattern->as<TemplateAliasNode>();
	if (!alias.is_deferred() || alias.targetMemberTemplateSegments().empty()) {
		return std::nullopt;
	}
	CanonicalTypeTransaction transaction(table);
	const TemplateArgInfoVector& alias_arguments = type_info.templateArgs();
	const std::optional<TypeId> alias_specialization = importCanonicalAliasTemplateSpecialization(
		table, *alias_decl, std::span<const TypeInfo::TemplateArgInfo>(alias_arguments.data(), alias_arguments.size()));
	if (!alias_specialization.has_value()) {
		return std::nullopt;
	}
	const std::optional<TypeId> target = requireFrontendContext().templateDecls().canonicalAliasTarget(*alias_specialization);
	if (!target.has_value() || !isMigratableItaniumSpecialization(table, *target)) {
		return std::nullopt;
	}
	transaction.commit();
	return target;
}

// A member template of a plain class loses its enclosing Record when the class
// is not a template-owned owner. Recompose it from the published declaring
// class EntityId and the member's canonical TemplateDeclId and arguments, so
// the owner is never inferred from a qualified spelling or source position.
inline std::optional<TypeId> tryResolvePlainOwnerMemberSpecialization(CanonicalTypeTable& table, TypeId materialized) {
	std::vector<TypeId> chain;
	TypeId link = materialized;
	while (table.node(link).kind == CanonicalTypeKind::TemplateSpecialization) {
		chain.push_back(link);
		const TypeId owner = resolvePublishedCanonicalOwner(table, table.templateSpecializationOwner(link));
		if (!owner) {
			break;
		}
		if (std::find(chain.begin(), chain.end(), owner) != chain.end()) {
			return std::nullopt;
		}
		link = owner;
	}
	if (chain.empty() || table.node(link).kind != CanonicalTypeKind::TemplateSpecialization || table.templateSpecializationOwner(link)) {
		return std::nullopt;
	}
	std::reverse(chain.begin(), chain.end());
	const TypeId root = chain.front();
	const TemplateDeclId root_member = table.templateSpecializationDecl(root);
	const std::optional<OwnerId> root_owner = requireFrontendContext().templateDecls().primaryClassTemplateOwner(root_member);
	if (!root_owner.has_value() || !isClassOwnedOwnerId(*root_owner)) {
		return std::nullopt;
	}
	const std::optional<ASTNode> pattern = requireFrontendContext().templateDecls().primaryClassTemplatePattern(root_member);
	if (!pattern.has_value() || !pattern->is<TemplateClassDeclarationNode>()) {
		return std::nullopt;
	}
	const std::string_view declared = StringTable::getStringView(pattern->as<TemplateClassDeclarationNode>().class_decl_node().name());
	const size_t separator = declared.rfind("::");
	if (separator == std::string_view::npos) {
		return std::nullopt;
	}
	const std::string_view owner_name = declared.substr(0, separator);
	const TypeInfo* const root_info = tryFindPublishedCanonicalClassTypeInfo(table, root);
	if (root_info == nullptr) {
		return std::nullopt;
	}
	const NamespaceHandle ns = root_info->namespaceHandle().isValid() ? root_info->namespaceHandle() : root_info->sourceNamespace();
	StringHandle owner_handle = tryResolveItaniumMemberPointerClassInNamespace(buildNamespacePathFromHandle(ns), StringTable::getOrInternStringHandle(owner_name));
	if (!owner_handle.isValid()) {
		owner_handle = StringTable::getOrInternStringHandle(owner_name);
	}
	const auto owner_it = getTypesByNameMap().find(owner_handle);
	if (owner_it == getTypesByNameMap().end() || owner_it->second == nullptr) {
		return std::nullopt;
	}
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImport imported_owner = importCanonicalClassTypeInfo(table, *owner_it->second);
	if (imported_owner.status != CanonicalTypeImportStatus::Supported || table.node(imported_owner.type).kind != CanonicalTypeKind::Record ||
		table.recordEntity(imported_owner.type) != classEntityFromOwnerId(*root_owner)) {
		return std::nullopt;
	}
	transaction.commit();
	TypeId resolved = imported_owner.type;
	for (const TypeId specialization : chain) {
		TemplateVector<CanonicalTemplateArgument, 4> arguments;
		for (TypeId argument_link = table.templateSpecializationArguments(specialization); argument_link; argument_link = table.templateArgumentNext(argument_link)) {
			if (table.templateArgumentKind(argument_link) != CanonicalTemplateArgKind::Type) {
				return std::nullopt;
			}
			const TypeId argument = table.templateArgumentType(argument_link);
			if (table.hasDependentTypeComponents(argument)) {
				return std::nullopt;
			}
			arguments.push_back(CanonicalTemplateArgument::makeType(argument));
		}
		resolved = table.memberTemplateSpecialization(table.templateSpecializationDecl(specialization), resolved, arguments);
	}
	if (!isMigratableItaniumSpecialization(table, resolved)) {
		return std::nullopt;
	}
	return resolved;
}

template <typename OutputType>
inline void appendItaniumAddress(OutputType& output, CanonicalTypeTable& table, const TemplateAddressTarget& target);

template <typename OutputType, bool UseSubstitutions>
inline void appendCanonicalItaniumTemplateTemplateArgument(OutputType& output, CanonicalTypeTable& table, TypeId arg_link);

// Encode types, integral values and direct addresses from published identities.
template <typename OutputType, bool UseSubstitutions>
inline void appendCanonicalItaniumTemplateArgs(OutputType& output, CanonicalTypeTable& table, TypeId specialization) {
	output += 'I';
	for (TypeId link = table.templateSpecializationArguments(specialization); link; link = table.templateArgumentNext(link)) {
		switch (table.templateArgumentKind(link)) {
		case CanonicalTemplateArgKind::Type: {
			const TypeId argument = table.templateArgumentType(link);
			if constexpr (UseSubstitutions) {
				appendCanonicalItaniumTypeCodeWithSubstitution(output, table, argument);
			} else {
				appendCanonicalItaniumTypeCode(output, table, argument);
			}
			break;
		}
		case CanonicalTemplateArgKind::Value: {
			const TypeId value = table.templateArgumentValue(link);
			const CanonicalTypeNode value_node = table.node(value);
			if (const auto target = tryGetTemplateAddressTarget(table, value_node)) {
				appendItaniumAddress(output, table, *target);
				break;
			}
			const bool null_pointer = value_node.kind == CanonicalTypeKind::NullPointerValue;
			if ((!null_pointer && value_node.kind != CanonicalTypeKind::IntegralValue) || !value_node.child) {
				throw InternalError("Itanium name mangling: unsupported canonical template value");
			}
			const CanonicalTypeNode representation = table.node(value_node.child);
			if (!null_pointer && representation.kind != CanonicalTypeKind::Builtin) {
				throw InternalError("Itanium name mangling: canonical template argument has no builtin value type");
			}
			output += 'L';
			if constexpr (UseSubstitutions) {
				appendCanonicalItaniumTypeCodeWithSubstitution(output, table, value_node.child);
			} else {
				appendCanonicalItaniumTypeCode(output, table, value_node.child);
			}
			if (null_pointer) {
				output += '0';
			} else if (canonicalBuiltinIsSigned(representation.builtin) && static_cast<int64_t>(value_node.array_extent) < 0) {
				output += 'n';
				output += static_cast<uint64_t>(0) - value_node.array_extent;
			} else {
				output += value_node.array_extent;
			}
			output += 'E';
			break;
		}
		case CanonicalTemplateArgKind::Template: {
			appendCanonicalItaniumTemplateTemplateArgument<OutputType, UseSubstitutions>(output, table, link);
			break;
		}
		default:
			throw InternalError("Itanium name mangling: unsupported canonical template argument");
		}
	}
	output += 'E';
}

// A nested-name segment is either a literal component (namespace or primary name)
// or a canonical template-argument list. Its key is the accumulated encoding
// without the N...E wrapper, which is the Itanium substitution-table form.
struct ItaniumCanonicalNameSegment {
	std::string key;
	std::string literal;
	TypeId args_owner{};
	bool is_args = false;
	bool substitution_candidate = true;
};

inline NamespaceHandle canonicalItaniumRootNamespace(CanonicalTypeTable& table, TypeId root) {
	if (table.node(root).kind == CanonicalTypeKind::TemplateSpecialization) {
		return tryGetCanonicalTemplatePrimaryComponents(table.templateSpecializationDecl(root)).ns;
	}
	const TypeInfo* const root_info = tryFindPublishedCanonicalClassTypeInfo(table, root);
	if (root_info == nullptr) {
		throw InternalError("Itanium name mangling: nested owner has no published namespace");
	}
	return root_info->namespaceHandle().isValid() ? root_info->namespaceHandle() : root_info->sourceNamespace();
}

// Encode a canonical nested-name chain. Every prefix is a substitution
// candidate. The suffix can name a function or a namespace-scope object.
template <typename OutputType, bool UseSubstitutions, typename AppendSuffix>
inline void appendCanonicalItaniumNameChainWithSuffix(OutputType& output, CanonicalTypeTable& table, NamespaceHandle ns, std::span<const TypeId> chain,
	std::string_view function_qualifier_prefix, bool has_suffix, AppendSuffix append_suffix) {
	std::vector<ItaniumCanonicalNameSegment> segments;
	std::string accumulated_key;
	const auto append_literal_segment = [&](std::string literal, bool is_std) {
		accumulated_key += literal;
		segments.push_back({accumulated_key, std::move(literal), {}, false, !is_std});
	};
	for (const std::string_view component : buildNamespacePathFromHandle(ns)) {
		StringBuilder literal_builder(gTemporaryChunkedStringAllocator);
		if (component == "std") {
			literal_builder.append("St");
		} else if (component.empty()) {
			literal_builder.append("12_GLOBAL__N_1");
			noteItaniumAnonymousNamespaceComponent(output);
		} else {
			literal_builder.append(static_cast<uint64_t>(component.size())).append(component);
		}
		const std::string literal(literal_builder.preview());
		literal_builder.reset();
		append_literal_segment(literal, component == "std");
	}
	for (const TypeId member : chain) {
		const bool is_specialization = table.node(member).kind == CanonicalTypeKind::TemplateSpecialization;
		const std::string_view primary = is_specialization ? tryGetCanonicalTemplatePrimaryName(table, member) : tryGetSimpleAbiRecordName(table, member);
		if (primary.empty()) {
			throw InternalError("Itanium name mangling: nested owner has no published primary name");
		}
		StringBuilder literal_builder(gTemporaryChunkedStringAllocator);
		literal_builder.append(static_cast<uint64_t>(primary.size())).append(primary);
		const std::string primary_literal(literal_builder.preview());
		literal_builder.reset();
		append_literal_segment(std::move(primary_literal), false);
		if (!is_specialization) {
			continue;
		}
		StringBuilder args_builder;
		appendCanonicalItaniumTemplateArgs<StringBuilder, false>(args_builder, table, member);
		const std::string args(args_builder.commit());
		accumulated_key += args;
		segments.push_back({accumulated_key, {}, member, true, true});
	}
	if constexpr (ItaniumSubsAware<OutputType>) {
		if (!has_suffix && output.tryEmitSubstitution(segments.back().key)) {
			return;
		}
	}
	output += 'N';
	output += function_qualifier_prefix;
	size_t start = 0;
	if constexpr (ItaniumSubsAware<OutputType>) {
		for (size_t index = segments.size(); index > 0; --index) {
			if (output.hasSubstitution(segments[index - 1].key)) {
				start = index - 1;
				(void)output.tryEmitSubstitution(segments[start].key);
				++start;
				break;
			}
		}
	}
	for (size_t index = start; index < segments.size(); ++index) {
		const ItaniumCanonicalNameSegment& segment = segments[index];
		if (segment.is_args) {
			appendCanonicalItaniumTemplateArgs<OutputType, UseSubstitutions>(output, table, segment.args_owner);
		} else {
			output += segment.literal;
		}
		if constexpr (ItaniumSubsAware<OutputType>) {
			if (segment.substitution_candidate) {
				output.addSubstitution(segment.key);
			}
		}
	}
	append_suffix(output, accumulated_key);
	output += 'E';
}

template <typename OutputType, bool UseSubstitutions>
inline void appendCanonicalItaniumNameChain(OutputType& output, CanonicalTypeTable& table, std::span<const TypeId> chain,
	std::string_view function_qualifier_prefix, std::string_view suffix) {
	appendCanonicalItaniumNameChainWithSuffix<OutputType, UseSubstitutions>(output, table, canonicalItaniumRootNamespace(table, chain.front()), chain,
		function_qualifier_prefix, !suffix.empty(), [suffix](OutputType& target, std::string&) { target += suffix; });
}

template <typename OutputType, bool UseSubstitutions>
inline void appendCanonicalItaniumFunctionParameters(OutputType& output, CanonicalTypeTable& table, TypeId function) {
	const TypeId parameters = table.functionParameters(function);
	if (!parameters) {
		output += 'v';
	}
	for (TypeId link = parameters; link; link = table.functionParameterNext(link)) {
		const TypeId parameter = table.functionParameterType(link);
		if constexpr (UseSubstitutions) {
			appendCanonicalItaniumTypeCodeWithSubstitution(output, table, parameter);
		} else {
			appendCanonicalItaniumTypeCode(output, table, parameter);
		}
	}
}

template <typename OutputType>
inline void appendItaniumAddress(OutputType& output, CanonicalTypeTable& table, const TemplateAddressTarget& target) {
	const auto append_name = [&](OutputType& out) {
		out += static_cast<uint64_t>(target.name.view().size());
		out += target.name.view();
	};
	// Expression argument, unary address-of, external-name literal.
	output += "XadL_Z";
	if (target.ns.isGlobal() && !target.declaring_class) {
		append_name(output);
	} else {
		const std::span<const TypeId> chain(&target.declaring_class, target.declaring_class ? 1u : 0u);
		appendCanonicalItaniumNameChainWithSuffix<OutputType, ItaniumSubsAware<OutputType>>(output, table, target.ns, chain, {}, true,
			[&](OutputType& out, std::string&) { append_name(out); });
	}
	if (target.function) {
		// An ordinary function name includes its bare parameter list, without
		// the result or the F...E wrapper used for a function type.
		appendCanonicalItaniumFunctionParameters<OutputType, ItaniumSubsAware<OutputType>>(output, table, target.function);
	}
	output += "EE";
}

// Compose a member-owned class-template specialization from the published
// canonical owner chain, each member's TemplateDeclId, and each member's own
// argument TypeIds. Every prefix is a substitution candidate, so a repeated
// owner prefix or a repeated full specialization emits one back-reference.
template <typename OutputType, bool UseSubstitutions>
inline void appendCanonicalItaniumMemberTemplateSpecializationName(OutputType& output, CanonicalTypeTable& table, TypeId specialization) {
	std::vector<TypeId> chain;
	TypeId link = specialization;
	while (true) {
		chain.push_back(link);
		if (table.node(link).kind != CanonicalTypeKind::TemplateSpecialization) {
			break;
		}
		const TypeId owner = resolvePublishedCanonicalOwner(table, table.templateSpecializationOwner(link));
		if (!owner) {
			break;
		}
		if (std::find(chain.begin(), chain.end(), owner) != chain.end()) {
			throw InternalError("Itanium name mangling: cyclic member template owner chain");
		}
		link = owner;
	}
	std::reverse(chain.begin(), chain.end());
	appendCanonicalItaniumNameChain<OutputType, UseSubstitutions>(output, table, chain, {}, {});
}

// Mangle a class-template specialization from its canonical TemplateDeclId and
// argument TypeIds. The primary's published name is the ABI spelling;
// instantiated registry names and their hash suffixes never reach a symbol.
// Unpublished facts stay unencoded here.
template <typename OutputType, bool UseSubstitutions>
inline void appendCanonicalItaniumTemplateSpecializationName(OutputType& output, CanonicalTypeTable& table, TypeId specialization) {
	const CanonicalTypeNode node = table.node(specialization);
	if (node.kind != CanonicalTypeKind::TemplateSpecialization) {
		throw InternalError("Itanium name mangling: unsupported canonical class-template family");
	}
	if (table.templateSpecializationOwner(specialization)) {
		appendCanonicalItaniumMemberTemplateSpecializationName<OutputType, UseSubstitutions>(output, table, specialization);
		return;
	}
	const CanonicalTemplatePrimaryComponents components = tryGetCanonicalTemplatePrimaryComponents(table.templateSpecializationDecl(specialization));
	if (components.name.empty()) {
		throw InternalError("Itanium name mangling: template specialization has no published primary name");
	}
	const std::string_view qualified_name = buildQualifiedNameFromHandle(components.ns, components.name);
	// Encode the argument list once. Reusing it for both the substitution key
	// and a non-substituting output keeps a deep argument chain linear instead
	// of expanding it again at every nesting level.
	StringBuilder args_builder;
	appendCanonicalItaniumTemplateArgs<StringBuilder, false>(args_builder, table, specialization);
	const std::string args(args_builder.commit());
	StringBuilder key_builder;
	key_builder.append(computeItaniumTypeSubstitutionKey(qualified_name)).append(args);
	const std::string_view full_key = key_builder.commit();
	appendItaniumTemplateIdName(output, qualified_name, full_key, [&](OutputType& args_output) {
		if constexpr (ItaniumSubsAware<OutputType>) {
			appendCanonicalItaniumTemplateArgs<OutputType, true>(args_output, table, specialization);
		} else {
			args_output += args;
		}
	}, ItaniumTemplateIdNesting::Inferred);
}

inline std::string_view canonicalBuiltinItaniumTypeCode(CanonicalBuiltinKind kind) {
	static constexpr std::string_view codes[] = {
		"v", "b", "c", "a", "h", "w", "Du", "Ds", "Di", "s", "t",
		"i", "j", "l", "m", "x", "y", "f", "d", "e", "Dn"};
	static_assert(sizeof(codes) / sizeof(codes[0]) == static_cast<size_t>(CanonicalBuiltinKind::Count));
	if (kind >= CanonicalBuiltinKind::Count) {
		throw InternalError("Itanium name mangling: unknown canonical builtin kind");
	}
	return codes[static_cast<uint8_t>(kind)];
}

template <typename OutputType, bool UseSubstitutions>
inline void appendCanonicalItaniumTypeCodeImpl(OutputType& output, CanonicalTypeTable& table, TypeId type);

template <typename OutputType>
inline void appendCanonicalItaniumTypeCode(OutputType& output, CanonicalTypeTable& table, TypeId type) {
	appendCanonicalItaniumTypeCodeImpl<OutputType, false>(output, table, type);
}

// Substitution candidate keys are built from the fully expanded canonical
// encoding. RTTI callers deliberately use the un-substituted form above, so
// only function-symbol mangling opts into this wrapper.
template <typename OutputType>
inline void appendCanonicalItaniumTypeCodeWithSubstitution(OutputType& output, CanonicalTypeTable& table, TypeId type) {
	if constexpr (!ItaniumSubsAware<OutputType>) {
		appendCanonicalItaniumTypeCode(output, table, type);
		return;
	}
	const CanonicalTypeNode node = table.node(type);
	if (node.kind == CanonicalTypeKind::TemplateSpecialization) {
		const TypeId specialization = tryResolvePlainOwnerMemberSpecialization(table, type).value_or(type);
		if (isEncodableItaniumSpecializationNode(table, specialization)) {
			appendCanonicalItaniumTemplateSpecializationName<OutputType, true>(output, table, specialization);
			return;
		}
	}
	// Nominal and builtin types are handled by the name encoder's own
	// substitution table: N...E is not a separate candidate from its prefix.
	if (node.kind == CanonicalTypeKind::Builtin ||
		node.kind == CanonicalTypeKind::Record ||
		node.kind == CanonicalTypeKind::NestedRecord ||
		node.kind == CanonicalTypeKind::Enum) {
		appendCanonicalItaniumTypeCode(output, table, type);
		return;
	}
	StringBuilder key_builder;
	appendCanonicalItaniumTypeCode(key_builder, table, type);
	std::string substitution_key(key_builder.commit());
	if (output.tryEmitSubstitution(substitution_key)) {
		return;
	}
	appendCanonicalItaniumTypeCodeImpl<OutputType, true>(output, table, type);
	output.addSubstitution(std::move(substitution_key));
}

// Append the encoding of a canonical Function node. Member-function cv-qualifiers
// and noexcept precede F, while varargs and the reference qualifier follow the
// parameter types, per the Itanium C++ ABI type grammar.
template <typename OutputType, bool UseSubstitutions>
inline void appendCanonicalItaniumFunctionTypeCodeImpl(OutputType& output, CanonicalTypeTable& table, TypeId function, bool include_noexcept) {
	const CanonicalTypeNode node = table.node(function);
	if (node.kind != CanonicalTypeKind::Function) {
		throw InternalError("Itanium name mangling: canonical member pointer does not point at a function type");
	}
	// The Itanium ABI does not encode a calling convention in a function type;
	// target-specific conventions (for example vectorcall) use a different
	// name-encoding mechanism. The convention stays in the canonical TypeId and
	// in the MSVC path; only an unknown convention fails closed here.
	const uint8_t calling_convention = static_cast<uint8_t>(node.builtin);
	if (calling_convention >= static_cast<uint8_t>(CanonicalCallingConvention::Count)) {
		throw InternalError("Itanium name mangling: canonical function uses an unknown calling convention");
	}
	if (hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::DependentNoexceptFunction)) {
		throw InternalError("Itanium name mangling: canonical function has a dependent noexcept specification");
	}
	appendItaniumCVQualifier(output, node.qualifiers);
	if (include_noexcept && hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::NoexceptFunction)) {
		output += "Do";
	}
	output += 'F';
	if constexpr (UseSubstitutions) {
		appendCanonicalItaniumTypeCodeWithSubstitution(output, table, node.child);
	} else {
		appendCanonicalItaniumTypeCode(output, table, node.child);
	}
	appendCanonicalItaniumFunctionParameters<OutputType, UseSubstitutions>(output, table, function);
	if (hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::VariadicFunction)) {
		output += 'z';
	}
	if (hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::FunctionLValueRef)) {
		output += 'R';
	} else if (hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::FunctionRValueRef)) {
		output += 'O';
	}
	output += 'E';
}

template <typename OutputType>
inline void appendCanonicalItaniumFunctionTypeCode(OutputType& output, CanonicalTypeTable& table, TypeId function, bool include_noexcept) {
	appendCanonicalItaniumFunctionTypeCodeImpl<OutputType, false>(output, table, function, include_noexcept);
}

template <typename OutputType, bool UseSubstitutions>
inline void appendCanonicalItaniumTypeCodeImpl(OutputType& output, CanonicalTypeTable& table, TypeId type) {
	auto append_child = [&](TypeId child) {
		if constexpr (UseSubstitutions) {
			appendCanonicalItaniumTypeCodeWithSubstitution(output, table, child);
		} else {
			appendCanonicalItaniumTypeCode(output, table, child);
		}
	};
	const CanonicalTypeNode node = table.node(type);
	switch (node.kind) {
	case CanonicalTypeKind::Builtin:
		output += canonicalBuiltinItaniumTypeCode(node.builtin);
		return;
	case CanonicalTypeKind::TemplateParameter: {
		// A function template's own parameter list is at depth zero, so the
		// published ordinal is the complete Itanium template-parameter number.
		const uint32_t index = unpackTemplateParameterIndex(node.array_extent);
		output += 'T';
		if (index != 0) {
			output += static_cast<uint64_t>(index - 1);
		}
		output += '_';
		return;
	}
	case CanonicalTypeKind::Qualified:
		appendItaniumCVQualifier(output, node.qualifiers);
		append_child(node.child);
		return;
	case CanonicalTypeKind::Pointer:
		output += 'P';
		append_child(node.child);
		return;
	case CanonicalTypeKind::LValueReference:
		output += 'R';
		append_child(node.child);
		return;
	case CanonicalTypeKind::RValueReference:
		output += 'O';
		append_child(node.child);
		return;
	case CanonicalTypeKind::Array:
		output += 'A';
		if (hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::KnownArrayBound)) {
			output += static_cast<int64_t>(node.array_extent);
		}
		output += '_';
		append_child(node.child);
		return;
	case CanonicalTypeKind::Function:
		appendCanonicalItaniumFunctionTypeCodeImpl<OutputType, UseSubstitutions>(output, table, type, true);
		return;
	case CanonicalTypeKind::MemberObjectPointer:
	case CanonicalTypeKind::MemberFunctionPointer:
		output += 'M';
		append_child(resolvePublishedCanonicalOwner(table, table.memberPointerOwner(type)));
		append_child(node.child);
		return;
	case CanonicalTypeKind::Record:
	case CanonicalTypeKind::NestedRecord:
	case CanonicalTypeKind::Enum:
		appendCanonicalItaniumTypeName(output, table, type);
		return;
	case CanonicalTypeKind::TemplateSpecialization:
		if (isEncodableItaniumSpecializationNode(table, type)) {
			appendCanonicalItaniumTemplateSpecializationName<OutputType, UseSubstitutions>(output, table, type);
			return;
		}
		appendCanonicalItaniumTypeName(output, table, type);
		return;
	default:
		throw InternalError("Itanium name mangling: canonical type kind is not encodable");
	}
}

// Resolve the published enclosing class of a plain record from its declaration
// EntityId owner chain. The EntityId selects the declaration; no flattened
// spelling or AST address decides the owner. A namespace-owned or unpublished
// record has no enclosing class entity.
inline EntityId tryGetPublishedEnclosingClassEntity(const DeclarationBuilder& declarations, EntityId entity) {
	if (!entity || entity.value > declarations.entityCount()) {
		return EntityId{};
	}
	const EntityRecord& record = declarations.entity(entity);
	if (record.kind != static_cast<uint8_t>(DeclKind::Class)) {
		return EntityId{};
	}
	const OwnerId owner = record.owner_id;
	if (!isClassOwnedOwnerId(owner)) {
		return EntityId{};
	}
	const EntityId enclosing = classEntityFromOwnerId(owner);
	if (!enclosing || enclosing.value > declarations.entityCount() ||
		declarations.entity(enclosing).kind != static_cast<uint8_t>(DeclKind::Class)) {
		return EntityId{};
	}
	return enclosing;
}

// Build the canonical owner chain from the outermost owner to `owner`. Every
// component must have a published ABI name and the root must resolve to the
// namespace the chain encoder will use, so a validated chain never aborts the
// encoder. A chain may be a plain record, a nested record, a class-template
// specialization, or any mix of those; the caller decides which shapes it
// migrates. Plain nested classes are linked through their published declaration
// owner EntityIds rather than nested-record canonical rows, which are reserved
// for template-specialization owners.
inline bool tryBuildCanonicalItaniumOwnerChain(CanonicalTypeTable& table, TypeId owner, std::vector<TypeId>& chain) {
	TypeId link = owner;
	while (true) {
		const CanonicalTypeKind kind = table.node(link).kind;
		if (kind != CanonicalTypeKind::NestedRecord && kind != CanonicalTypeKind::TemplateSpecialization && kind != CanonicalTypeKind::Record) {
			return false;
		}
		chain.push_back(link);
		TypeId parent{};
		if (kind == CanonicalTypeKind::NestedRecord) {
			// A nested record always has an owner; a missing owner link means the
			// canonical row lost the enclosing class, so the chain cannot be
			// rebuilt from identity and this shape must fail closed.
			const TypeId owner_link = table.nestedRecordOwner(link);
			if (!owner_link) {
				return false;
			}
			parent = resolvePublishedCanonicalOwner(table, owner_link);
			if (!parent) {
				return false;
			}
		} else if (kind == CanonicalTypeKind::TemplateSpecialization) {
			parent = resolvePublishedCanonicalOwner(table, table.templateSpecializationOwner(link));
		} else if (kind == CanonicalTypeKind::Record) {
			const EntityId enclosing = tryGetPublishedEnclosingClassEntity(requireFrontendContext().declarationBuilder(), table.recordEntity(link));
			if (!enclosing) {
				break;
			}
			parent = resolvePublishedCanonicalOwner(table, table.record(enclosing));
		}
		if (!parent) {
			break;
		}
		if (std::find(chain.begin(), chain.end(), parent) != chain.end()) {
			return false;
		}
		link = parent;
	}
	std::reverse(chain.begin(), chain.end());
	for (const TypeId member : chain) {
		if (table.node(member).kind == CanonicalTypeKind::TemplateSpecialization) {
			if (!isMigratableItaniumSpecialization(table, member) || tryGetCanonicalTemplatePrimaryName(table, member).empty()) {
				return false;
			}
			// A primary owned by a class has no namespace to encode on its own; its
			// enclosing owner must be part of the chain. When the owner link was not
			// published the chain collapses to the bare member name, which would
			// collide with the same member in another class.
			const CanonicalTemplatePrimaryComponents components = tryGetCanonicalTemplatePrimaryComponents(table.templateSpecializationDecl(member));
			if (!components.name.empty() && !components.ns.isValid() && chain.size() == 1) {
				return false;
			}
		} else if (tryGetSimpleAbiRecordName(table, member).empty()) {
			return false;
		}
	}
	const TypeId root = chain.front();
	if (table.node(root).kind != CanonicalTypeKind::TemplateSpecialization) {
		const TypeInfo* const root_info = tryFindPublishedCanonicalClassTypeInfo(table, root);
		if (root_info == nullptr) {
			return false;
		}
		// A Record root carries only one literal component, so its published name
		// must be exactly that component under the namespace the chain encoder
		// will emit. A flattened nested-class spelling such as `Outer::Inner`
		// with a global namespace handle has no prefix to encode and must fail
		// closed instead of publishing a bare `Inner`.
		const std::string_view published = StringTable::getStringView(root_info->name());
		const NamespaceHandle root_ns = root_info->namespaceHandle().isValid() ? root_info->namespaceHandle() : root_info->sourceNamespace();
		const std::string_view namespace_prefix = gNamespaceRegistry.getQualifiedName(root_ns);
		const std::string_view simple = tryGetSimpleAbiRecordName(table, root);
		if (simple.empty()) {
			return false;
		}
		if (namespace_prefix.empty()) {
			if (published != simple) {
				return false;
			}
		} else if (published.size() != namespace_prefix.size() + 2 + simple.size() ||
			!published.starts_with(namespace_prefix) ||
			published.substr(namespace_prefix.size(), 2) != "::" ||
			published.substr(namespace_prefix.size() + 2) != simple) {
			return false;
		}
	}
	return true;
}

// Encode an Itanium <template-prefix> from a published template-template
// argument identity. Namespace primaries use the type-name substitution path
// (prefix candidates are registered without N...E); template-owned primaries
// encode their concrete enclosing specialization chain from canonical identity.
// Unpublishable owner chains fail closed instead of emitting a bare member name.
template <typename OutputType, bool UseSubstitutions>
inline bool tryAppendItaniumPublishedTemplateTemplateArgument(OutputType& output, CanonicalTypeTable& table,
	const CanonicalTemplateTemplateArgumentName& resolved) {
	if (!resolved.owner_specialization) {
		StringBuilder builder;
		for (const std::string_view component : resolved.components) {
			builder.append(component).append("::");
		}
		builder.append(resolved.template_name);
		const StringHandle qualified = StringTable::getOrInternStringHandle(builder.commit());
		const std::string_view qualified_name = StringTable::getStringView(qualified);
		if constexpr (UseSubstitutions) {
			appendItaniumTypeNameWithSubstitution(output, qualified_name);
		} else {
			appendItaniumQualifiedTypeName(output, qualified_name);
		}
		return true;
	}
	std::vector<TypeId> chain;
	if (!tryBuildCanonicalItaniumOwnerChain(table, resolved.owner_specialization, chain)) {
		return false;
	}
	const NamespaceHandle ns = canonicalItaniumRootNamespace(table, chain.front());
	const std::string_view terminal_name = resolved.template_name;
	// The full template-owned <template-prefix> (owner chain plus terminal
	// template name) is itself one substitution candidate: build its key from
	// the same canonical chain encoder before emitting, so repeats back-reference
	// it directly rather than only its owner prefix.
	std::string full_key;
	if constexpr (UseSubstitutions && ItaniumSubsAware<OutputType>) {
		{
			StringBuilder key_builder;
			appendCanonicalItaniumNameChainWithSuffix<StringBuilder, false>(key_builder, table, ns, chain, {}, true,
				[terminal_name, &full_key](StringBuilder&, std::string& prefix) {
					prefix += std::to_string(terminal_name.size());
					prefix += terminal_name;
					full_key = std::move(prefix);
				});
			key_builder.reset();
		}
		if (output.tryEmitSubstitution(full_key)) {
			return true;
		}
	}
	appendCanonicalItaniumNameChainWithSuffix<OutputType, UseSubstitutions>(output, table, ns, chain, {}, true,
		[terminal_name](OutputType& target, std::string& prefix) {
			const size_t owner_length = prefix.size();
			StringBuilder literal(gTemporaryChunkedStringAllocator);
			literal.append(static_cast<uint64_t>(terminal_name.size())).append(terminal_name);
			prefix += literal.preview();
			literal.reset();
			target += std::string_view(prefix).substr(owner_length);
			// The full template-owned <template-prefix> is itself a
			// substitution candidate, so repeated arguments back-reference it.
			if constexpr (UseSubstitutions && ItaniumSubsAware<OutputType>) {
				target.addSubstitution(std::move(prefix));
			}
		});
	return true;
}

template <typename OutputType, bool UseSubstitutions>
inline void appendCanonicalItaniumTemplateTemplateArgument(OutputType& output, CanonicalTypeTable& table, TypeId arg_link) {
	const TemplateDeclId primary = table.templateArgumentTemplate(arg_link);
	const TypeId owner = table.templateArgumentTemplateOwner(arg_link);
	const std::optional<CanonicalTemplateTemplateArgumentName> resolved =
		tryGetPublishedTemplateTemplateArgumentName(primary, owner);
	if (!resolved.has_value() ||
		!tryAppendItaniumPublishedTemplateTemplateArgument<OutputType, UseSubstitutions>(output, table, *resolved)) {
		throw InternalError("Itanium name mangling: unsupported canonical template template argument");
	}
}

// Compose an Itanium special-member name from the published canonical owner.
// The owner's EntityId/TypeId decides the name; an instantiated registry
// spelling never reaches the symbol. The final marker (C1/C2) is part of the
// unqualified name, so it stays outside the owner's substitution prefixes.
// An owner whose primary name is not published is still unmigrated; return
// false so the caller keeps the narrow compatibility spelling for that shape.
template <typename OutputType>
inline bool tryAppendCanonicalItaniumSpecialMemberOwner(OutputType& output, CanonicalTypeTable& table, TypeId owner, std::string_view marker) {
	if (table.node(owner).kind == CanonicalTypeKind::TemplateSpecialization) {
		owner = tryResolvePlainOwnerMemberSpecialization(table, owner).value_or(owner);
	}
	std::vector<TypeId> chain;
	if (!tryBuildCanonicalItaniumOwnerChain(table, owner, chain)) {
		return false;
	}
	appendCanonicalItaniumNameChain<OutputType, true>(output, table, chain, {}, marker);
	return true;
}

// A namespace path with an empty component belongs to an anonymous namespace,
// whose entities are translation-unit local. Walk the parent chain instead of
// materializing the path, because this runs for every special-member name.
inline bool hasAnonymousNamespaceComponent(NamespaceHandle namespace_handle) {
	while (namespace_handle.isValid() && !namespace_handle.isGlobal()) {
		if (gNamespaceRegistry.getName(namespace_handle).empty()) {
			return true;
		}
		namespace_handle = gNamespaceRegistry.getParent(namespace_handle);
	}
	return false;
}

// COFF spells an unnamed namespace as a translation-unit-specific source name,
// `?A0x<hash>`. Like MSVC and Clang, the hash is implementation-defined: local
// binding keeps two translation units apart, not the hash bytes. The component
// is published once from the primary source path on FrontendContext; it is not
// interned, so no ABI key derived from a StringHandle value can shift.
inline std::string_view tryGetMsvcAnonymousNamespaceComponent(NamespaceHandle namespace_handle) {
	if (!hasAnonymousNamespaceComponent(namespace_handle)) {
		return {};
	}
	const FrontendContext* frontend = FrontendContext::active();
	return frontend == nullptr ? std::string_view{} : frontend->msvcAnonymousNamespaceComponent();
}

// Legacy encoders receive the declaration namespace separately from the owner
// spelling. A published owner name may already contain that namespace, so strip
// exactly the matching prefix and keep every enclosing class component. The
// returned namespace components own their storage; the span is only valid while
// the returned value lives.
struct ItaniumLegacyOwnerName {
	StringHandle owner;
	std::vector<std::string_view> namespace_path;
};

inline ItaniumLegacyOwnerName resolveItaniumLegacyOwnerName(StringHandle owner_name, NamespaceHandle owner_namespace) {
	ItaniumLegacyOwnerName resolved{owner_name, {}};
	if (!owner_namespace.isValid()) {
		return resolved;
	}
	resolved.namespace_path = buildNamespacePathFromHandle(owner_namespace);
	if (resolved.namespace_path.empty()) {
		return resolved;
	}
	const std::string_view qualified_namespace = gNamespaceRegistry.getQualifiedName(owner_namespace);
	const std::string_view spelling = StringTable::getStringView(owner_name);
	if (!qualified_namespace.empty() && spelling.size() > qualified_namespace.size() + 2 &&
		spelling.starts_with(qualified_namespace) && spelling.substr(qualified_namespace.size(), 2) == "::") {
		resolved.owner = StringTable::getOrInternStringHandle(spelling.substr(qualified_namespace.size() + 2));
	}
	return resolved;
}

// Clang emits only the base-object constructor and destructor of a class that is
// translation-unit local: with no virtual bases the complete and base bodies are
// identical, and no other translation unit can call the complete variant. The
// owner's declaration namespace decides it, never the mangled spelling.
inline bool isTranslationUnitLocalClassOwner(const TypeInfo& owner) {
	return hasAnonymousNamespaceComponent(owner.namespaceHandle()) || hasAnonymousNamespaceComponent(owner.sourceNamespace());
}

// Virtual bases keep the existing split into complete and base variants; only
// the single-body case maps its complete variant to the base-object name.
inline bool splitsItaniumSpecialMemberVariants(const TypeInfo& owner) {
	const StructTypeInfo* const record = owner.getStructInfo();
	return record != nullptr && !record->virtual_bases.empty();
}

// Instantiated nested records publish their declaration namespace on the
// layout, so the owner's TypeInfo alone cannot decide translation-unit locality.
inline bool isTranslationUnitLocalSpecialMemberOwner(const TypeInfo& owner) {
	const StructTypeInfo* const record = owner.getStructInfo();
	const bool local_record = record != nullptr && hasAnonymousNamespaceComponent(record->getNamespaceHandle());
	return isTranslationUnitLocalClassOwner(owner) || local_record;
}

inline ConstructorVariant normalizeItaniumConstructorVariant(const TypeInfo& owner, ConstructorVariant variant) {
	if (!splitsItaniumSpecialMemberVariants(owner) && isTranslationUnitLocalSpecialMemberOwner(owner)) {
		return ConstructorVariant::BaseObject;
	}
	return variant;
}

inline DestructorVariant normalizeItaniumDestructorVariant(const TypeInfo& owner, DestructorVariant variant) {
	if (!splitsItaniumSpecialMemberVariants(owner) && isTranslationUnitLocalSpecialMemberOwner(owner)) {
		return DestructorVariant::BaseObject;
	}
	return variant;
}

inline TypeId tryImportCanonicalSpecialMemberOwner(CanonicalTypeTable& table, const TypeInfo& owner);

// Resolve the canonical TypeId that owns a member function. Published
// declarations are the only source: a plain record comes from its layout
// TypeInfo, and a class-template specialization composes from its primary
// TemplateDeclId and argument TypeIds. Shapes with no published identity return
// nullopt so the caller keeps its existing narrow spelling instead of guessing
// an owner.
inline std::optional<TypeId> tryImportCanonicalItaniumMemberOwner(CanonicalTypeTable& table, const TypeInfo& owner) {
	if (!owner.isTemplateInstantiation() || owner.isDependentPlaceholder()) {
		const TypeId imported = tryImportCanonicalSpecialMemberOwner(table, owner);
		return imported ? std::optional<TypeId>(imported) : std::nullopt;
	}
	if (const std::optional<TypeId> shallow = tryImportShallowSpecializationIdentity(table, owner)) {
		return shallow;
	}
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, owner);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	const TypeId surface = resolvePublishedCanonicalTarget(imported.type);
	TypeId specialization = table.resolveAliasTemplateSpecializations(surface);
	if (const std::optional<TypeId> plain_owner = tryResolvePlainOwnerMemberSpecialization(table, surface)) {
		specialization = *plain_owner;
	}
	if (!isMigratableItaniumSpecialization(table, specialization)) {
		return std::nullopt;
	}
	transaction.commit();
	return specialization;
}

// Resolve the published owner TypeInfo for a member-function name. The owner is
// looked up through the declaration namespace first, then as the raw spelling.
inline const TypeInfo* tryResolveMemberFunctionOwnerTypeInfo(StringHandle struct_name, std::span<const std::string_view> namespace_path) {
	if (!struct_name.isValid()) {
		return nullptr;
	}
	if (!namespace_path.empty()) {
		if (const TypeInfo* const qualified = findTypeByName(buildQualifiedNameFromStrings(namespace_path, struct_name)); qualified != nullptr) {
			return qualified;
		}
	}
	return findTypeByName(struct_name);
}

// The compatibility member encoder receives the owner spelling and declaration
// namespace separately. Recover the namespace from the published owner row when
// the caller has none, so a nested class in an anonymous namespace keeps its
// enclosing components and `12_GLOBAL__N_1` instead of flattening to a global
// `Outer::Inner` spelling.
inline ItaniumLegacyOwnerName resolveItaniumMemberOwnerName(StringHandle struct_name, std::span<const std::string_view> namespace_path) {
	const TypeInfo* const owner = tryResolveMemberFunctionOwnerTypeInfo(struct_name, namespace_path);
	if (owner == nullptr) {
		return {struct_name, {}};
	}
	const NamespaceHandle owner_namespace = owner->sourceNamespace().isValid() ? owner->sourceNamespace() : owner->namespaceHandle();
	return resolveItaniumLegacyOwnerName(struct_name, owner_namespace);
}

inline CVQualifier memberFunctionCV(const FunctionDeclarationNode& function) {
	CVQualifier cv = function.is_const_member_function() ? CVQualifier::Const : CVQualifier::None;
	if (function.is_volatile_member_function()) {
		cv |= CVQualifier::Volatile;
	}
	return cv;
}

inline std::string_view itaniumMemberQualifierPrefix(CVQualifier cv, ReferenceQualifier ref) {
	StringBuilder qualifiers(gTemporaryChunkedStringAllocator);
	appendItaniumCVQualifier(qualifiers, cv);
	if (ref == ReferenceQualifier::LValueReference) {
		qualifiers.append('R');
	} else if (ref == ReferenceQualifier::RValueReference) {
		qualifiers.append('O');
	}
	return qualifiers.commit();
}

// Encode a member function from the owner's canonical chain. The cv/ref
// qualifiers follow N, the unqualified name is ordinary (constructor marker,
// `aS`, or the source spelling with its length), and parameters use the same
// encoder and substitution state clang has after the nested-name. The chain
// carries the anonymous-namespace component from the owner's published
// namespace, so a class-template argument list and a nested owner both encode
// from identity instead of from an instantiated spelling. Owners without a
// published chain keep the flat record path.
template <typename OutputType>
inline bool tryAppendCanonicalItaniumMemberFunctionName(OutputType& output, StringHandle struct_name, std::span<const std::string_view> namespace_path,
	std::string_view func_name, std::span<const TypeSpecifierNode> param_types, bool is_variadic, bool is_const_method, ReferenceQualifier function_ref_qualifier,
	ConstructorVariant constructor_variant) {
	const TypeInfo* const owner = tryResolveMemberFunctionOwnerTypeInfo(struct_name, namespace_path);
	if (owner == nullptr || owner->isDependentPlaceholder() || func_name.empty() || func_name.front() == '~') {
		return false;
	}
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	const std::optional<TypeId> owner_type = tryImportCanonicalItaniumMemberOwner(table, *owner);
	if (!owner_type.has_value()) {
		return false;
	}
	std::vector<TypeId> chain;
	if (!tryBuildCanonicalItaniumOwnerChain(table, *owner_type, chain)) {
		return false;
	}
	const TypeId leaf = chain.back();
	const std::string_view owner_simple_name = table.node(leaf).kind == CanonicalTypeKind::TemplateSpecialization
		? tryGetCanonicalTemplatePrimaryName(table, leaf) : tryGetSimpleAbiRecordName(table, leaf);
	const std::string_view owner_spelling = StringTable::getStringView(struct_name);
	const size_t last_separator = owner_spelling.rfind("::");
	const std::string_view owner_spelling_leaf = last_separator == std::string_view::npos ? owner_spelling : owner_spelling.substr(last_separator + 2);
	if (owner_simple_name.empty()) {
		return false;
	}
	const auto function_qualifier_prefix = itaniumMemberQualifierPrefix(is_const_method ? CVQualifier::Const : CVQualifier::None, function_ref_qualifier);
	StringBuilder name_builder(gTemporaryChunkedStringAllocator);
	if (func_name == owner_simple_name || func_name == owner_spelling_leaf) {
		name_builder.append(constructor_variant == ConstructorVariant::BaseObject ? "C2" : "C1");
	} else if (func_name == "operator=") {
		name_builder.append("aS");
	} else {
		name_builder.append(static_cast<uint64_t>(func_name.size())).append(func_name);
	}
	const std::string_view unqualified_name = name_builder.commit();
	output += "_Z";
	appendCanonicalItaniumNameChain<OutputType, true>(output, table, chain, function_qualifier_prefix, unqualified_name);
	if (param_types.empty() && !is_variadic) {
		output += 'v';
	} else {
		for (const TypeSpecifierNode& parameter : param_types) {
			appendItaniumTypeCode(output, parameter, true);
		}
		if (is_variadic) {
			output += 'z';
		}
	}
	return true;
}

template <typename OutputType>
inline void appendItaniumOrderedDeclaratorTypeCode(OutputType& output, const TypeSpecifierNode& normalized, bool is_function_parameter) {
	const std::span<const DeclaratorComponent> components = normalized.declarator_components();
	for (size_t index = 0; index < components.size(); ++index) {
		const DeclaratorComponent& component = components[index];
		switch (component.kind) {
		case DeclaratorComponentKind::Pointer:
			if (!(is_function_parameter && index == 0)) {
				appendItaniumCVQualifier(output, component.cv_qualifier);
			}
			output += 'P';
			break;
		case DeclaratorComponentKind::LValueReference:
			output += 'R';
			break;
		case DeclaratorComponentKind::RValueReference:
			output += 'O';
			break;
		case DeclaratorComponentKind::Array:
			// A dependent extent (`payload == 0`, e.g. `template<int N> f(int(*)[N])`)
			// has no ABI expression here: the abstract-declarator projection keeps
			// no bound expression, so the legacy symbol encodes the unknown-bound
			// spelling instead of aborting the compiler. The canonical gate rejects
			// the shape and keeps the `$hash` fallback (see docs/KNOWN_ISSUES.md).
			output += 'A';
			if (component.payload != 0) {
				output += std::to_string(component.payload);
			}
			output += '_';
			break;
		case DeclaratorComponentKind::UnknownBoundArray:
			output += "A_";
			break;
		case DeclaratorComponentKind::Function:
			if (!normalized.has_function_signature()) {
				throw InternalError("Itanium name mangling: ordered callable declarator is not materialized");
			}
			// The signature owns the structured return type; outer wrappers have
			// already been emitted, including references directly to the function.
			appendItaniumFunctionTypeCode(output, normalized.function_signature());
			return;
		case DeclaratorComponentKind::MemberObjectPointer:
		case DeclaratorComponentKind::MemberFunctionPointer: {
			if (index + 1 != components.size() && component.kind != DeclaratorComponentKind::MemberFunctionPointer) {
				throw InternalError("Itanium name mangling: ordered member object pointer is not innermost");
			}
			const std::string_view class_name =
				getItaniumOrderedMemberPointerClassName(output, component, normalized);
			if (class_name.empty()) {
				throw InternalError("Itanium name mangling: ordered member pointer missing declaring class");
			}
			appendItaniumCVQualifier(output, component.cv_qualifier);
			if (component.kind == DeclaratorComponentKind::MemberObjectPointer) {
				output += 'M';
				appendItaniumTypeNameWithSubstitution(output, class_name);
				TypeSpecifierNode member_type = normalized;
				member_type.clear_declarator_shape();
				member_type.clear_member_class_identity();
				if (member_type.category() == TypeCategory::MemberObjectPointer) {
					if (!member_type.has_member_object_pointee()) {
						throw InternalError("Itanium name mangling: ordered member object pointer missing underlying member type");
					}
					member_type = member_type.member_object_pointee();
				}
				appendItaniumTypeCode(output, member_type, false);
				return;
			}
			if (!normalized.has_function_signature()) {
				throw InternalError("Itanium name mangling: ordered member function pointer missing function signature");
			}
			FunctionSignature signature = normalized.function_signature();
			if (index + 1 != components.size()) {
				TypeSpecifierNode return_type = buildFunctionSignatureReturnTypeForMangling(signature);
				return_type = applyOrderedReturnComponentsForMangling(return_type, components.subspan(index + 1));
				signature.setReturnType(makeFunctionTypeFromSpecifier(return_type));
			}
			appendItaniumMemberFunctionPointerTypeCode(output, class_name, signature);
			return;
		}
		}
	}

	const bool is_by_value = components.empty();
	if (!(is_function_parameter && is_by_value)) {
		appendItaniumCVQualifier(output, normalized.cv_qualifier());
	}

	TypeSpecifierNode base = normalized;
	base.clear_declarator_shape();
	base.set_cv_qualifier(CVQualifier::None);
	appendItaniumTypeCode(output, base, false);
}

inline bool hasCanonicalCallableShape(const TypeSpecifierNode& type_node) {
	if (type_node.has_function_signature() || type_node.has_member_class() ||
		type_node.category() == TypeCategory::Function ||
		type_node.category() == TypeCategory::FunctionPointer ||
		type_node.category() == TypeCategory::MemberFunctionPointer ||
		type_node.category() == TypeCategory::MemberObjectPointer) {
		return true;
	}
	if (!type_node.has_ordered_declarator()) {
		return false;
	}
	for (const DeclaratorComponent& component : type_node.declarator_components()) {
		if (component.kind == DeclaratorComponentKind::Function ||
			component.kind == DeclaratorComponentKind::MemberFunctionPointer ||
			component.kind == DeclaratorComponentKind::MemberObjectPointer) {
			return true;
		}
	}
	return false;
}

// A member pointer whose declaring class is a published canonical
// specialization uses that owner's identity instead of its flat registry name.
template <typename OutputType>
inline void appendItaniumMemberFunctionPointerTypeCodeWithCanonicalOwner(OutputType& output, CanonicalTypeTable& table,
	TypeId owner, const FunctionSignature& signature) {
	StringBuilder key_builder;
	key_builder += 'M';
	appendCanonicalItaniumTemplateSpecializationName<StringBuilder, false>(key_builder, table, owner);
	appendItaniumFunctionTypeCode(key_builder, signature);
	std::string substitution_key(key_builder.commit());
	if constexpr (ItaniumSubsAware<OutputType>) {
		if (output.tryEmitSubstitution(substitution_key)) {
			return;
		}
	}
	output += 'M';
	appendCanonicalItaniumTemplateSpecializationName<OutputType, true>(output, table, owner);
	appendItaniumFunctionTypeCode(output, signature);
	if constexpr (ItaniumSubsAware<OutputType>) {
		output.addSubstitution(std::move(substitution_key));
	}
}

// Callable and member-pointer parameters are encoded from the canonical type
// imported from the resolved declarator, never from the flat FunctionPointer
// projection. The import owns [dcl.fct]/5 adjustment and keeps ordered return
// and owner identities intact. A shape the adapter cannot import is not
// partially emitted from canonical facts; it stays on the existing encoder.
inline bool tryAppendItaniumCanonicalCallableTypeCode(ItaniumManglingCtx& output, const TypeSpecifierNode& type_node, bool is_function_parameter) {
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImportContext context = is_function_parameter ? CanonicalTypeImportContext::FunctionParameter : CanonicalTypeImportContext::Exact;
	const CanonicalTypeImport imported = importCanonicalTypeImpl(table, type_node, context);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return false;
	}
	transaction.commit();
	appendCanonicalItaniumTypeCodeWithSubstitution(output, table, imported.type);
	return true;
}

template <typename OutputType>
inline void appendItaniumTypeCode(OutputType& output, const TypeSpecifierNode& type_node, bool is_function_parameter) {
	TypeSpecifierNode parameter_adjusted_type = is_function_parameter ? type_node.adjusted_function_parameter_type() : type_node;
	TypeSpecifierNode normalized_type = normalizeTypeSpecifierForMangling(parameter_adjusted_type);
	const TypeSpecifierNode& normalized = normalized_type;
	if constexpr (ItaniumSubsAware<OutputType>) {
		if (hasCanonicalCallableShape(normalized) &&
			tryAppendItaniumCanonicalCallableTypeCode(output, normalized, is_function_parameter)) {
			return;
		}
	}
	if (normalized.has_ordered_declarator()) {
		appendItaniumOrderedDeclaratorTypeCode(output, normalized, is_function_parameter);
		return;
	}

	// Type constructors are encoded from outermost to innermost. A reference
	// preserves its referent's pointer CV, even in a function parameter.
	if (normalized.is_lvalue_reference()) {
		output += 'R';
	} else if (normalized.is_rvalue_reference()) {
		output += 'O';
	}
	const auto pointer_wrappers = normalized.legacy_declarator_pointer_wrappers();
	for (size_t index = pointer_wrappers.size(); index-- > 0;) {
		const bool skip_pointer_cv = is_function_parameter && !normalized.is_reference() && index + 1 == pointer_wrappers.size();
		if (!skip_pointer_cv) {
			appendItaniumCVQualifier(output, pointer_wrappers[index].cv_qualifier);
		}
		output += 'P';
	}

	// CV-qualifiers on the base type (come after pointer/reference)
	// According to Itanium ABI: K = const, V = volatile
	// NOTE: For function parameters passed by value (not pointer/reference),
	// top-level const is ignored per C++ standard [dcl.fct]p5
	const bool is_by_value = pointer_wrappers.empty() && !normalized.is_reference();
	const bool skip_cv = is_function_parameter && is_by_value;

	if (!skip_cv) {
		appendItaniumCVQualifier(output, normalized.cv_qualifier());
	}

	// Basic type codes (Itanium ABI section 5.1.5)
	switch (normalized.category()) {
	case TypeCategory::Void:
		output += 'v';
		break;
	case TypeCategory::Bool:
		output += 'b';
		break;
	case TypeCategory::Char:
			// Char can be signed or unsigned depending on qualifier
		if (normalized.qualifier() == TypeQualifier::Unsigned) {
			output += 'h';  // unsigned char
		} else if (normalized.qualifier() == TypeQualifier::Signed) {
			output += 'a';  // signed char
		} else {
			output += 'c';  // plain char (implementation-defined signedness)
		}
		break;
	case TypeCategory::UnsignedChar:
		output += 'h';
		break;
	case TypeCategory::WChar:
		output += 'w';
		break;   // wchar_t
	case TypeCategory::Char8:
		output += "Du";
		break;  // char8_t (C++20)
	case TypeCategory::Char16:
		output += "Ds";
		break;  // char16_t
	case TypeCategory::Char32:
		output += "Di";
		break;  // char32_t
	case TypeCategory::Short:
		output += 's';
		break;
	case TypeCategory::UnsignedShort:
		output += 't';
		break;
	case TypeCategory::Int:
		output += 'i';
		break;
	case TypeCategory::UnsignedInt:
		output += 'j';
		break;
	case TypeCategory::Long:
		output += 'l';
		break;
	case TypeCategory::UnsignedLong:
		output += 'm';
		break;
	case TypeCategory::LongLong:
		output += 'x';
		break;
	case TypeCategory::UnsignedLongLong:
		output += 'y';
		break;
	case TypeCategory::Float:
		output += 'f';
		break;
	case TypeCategory::Double:
		output += 'd';
		break;
	case TypeCategory::LongDouble:
		output += 'e';
		break;
	case TypeCategory::Struct:
	case TypeCategory::UserDefined:
	case TypeCategory::TypeAlias:
	case TypeCategory::Enum: {
			// Use appendItaniumQualifiedTypeName which correctly adds the N...E nested-name
			// wrapper for multi-component non-std types per the Itanium C++ ABI.
			// e.g., "foo::Bar"       -> "N3foo3BarE"   (N...E required for qualified types)
			//        "std::type_info" -> "St9type_info"  (std shorthand, no N...E)
			//        "MyClass"        -> "7MyClass"
		if (normalized.type_index().index() >= getTypeInfoCount()) {
			throw InternalError("Itanium name mangling: unknown struct/enum type index — cannot generate valid symbol");
		}
		const TypeInfo& type_info = getTypeInfo(normalized.type_index());
		if constexpr (ItaniumSubsAware<OutputType>) {
			bool owner_uses_legacy_name = false;
			if constexpr (requires(OutputType& candidate) { candidate.enclosingOwnerIsTemplateInstantiation(); }) {
				owner_uses_legacy_name = output.enclosingOwnerIsTemplateInstantiation();
			}
			if (!owner_uses_legacy_name && type_info.isTemplateInstantiation() && !type_info.isDependentPlaceholder()) {
				CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
				CanonicalTypeTransaction transaction(table);
				// A deferred alias target is read from the canonical fact published at
				// materialization; the substituted TypeInfo may have no canonical row.
				const std::optional<TypeId> aliased = tryResolveAliasedMemberSpecialization(table, type_node, type_info);
				if (aliased.has_value() && isMigratableItaniumSpecialization(table, *aliased)) {
					transaction.commit();
					appendCanonicalItaniumTemplateSpecializationName<OutputType, true>(output, table, *aliased);
					break;
				}
				const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, type_info);
				if (imported.status == CanonicalTypeImportStatus::Supported) {
					const TypeId surface = resolvePublishedCanonicalTarget(imported.type);
					TypeId specialization = table.resolveAliasTemplateSpecializations(surface);
					if (const std::optional<TypeId> plain_owner = tryResolvePlainOwnerMemberSpecialization(table, surface); plain_owner.has_value()) {
						specialization = *plain_owner;
					}
					if (isMigratableItaniumSpecialization(table, specialization)) {
						transaction.commit();
						appendCanonicalItaniumTemplateSpecializationName<OutputType, true>(output, table, specialization);
						break;
					}
				}
			}
		}
		const std::string_view struct_name_sv = getItaniumQualifiedTypeInfoName(type_info);

		appendItaniumTypeNameWithSubstitution(output, struct_name_sv);
		break;
	}
	case TypeCategory::Function:
	case TypeCategory::FunctionPointer: {
		if (!normalized.has_function_signature()) {
			throw InternalError(
				normalized.category() == TypeCategory::Function
					? "Itanium name mangling: Function type missing function signature"
					: "Itanium name mangling: FunctionPointer type missing function signature");
		}
		const FunctionSignature& sig = normalized.function_signature();
		if (normalized.category() == TypeCategory::FunctionPointer) {
			output += 'P';
		}
		appendItaniumFunctionTypeCode(output, sig);
		break;
	}
	case TypeCategory::MemberFunctionPointer: {
		if (!normalized.has_function_signature()) {
			throw InternalError(
				"Itanium name mangling: MemberFunctionPointer type missing function signature");
		}
		if constexpr (ItaniumSubsAware<OutputType>) {
			if (normalized.has_member_class_type_id()) {
				CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
				TypeId owner = resolvePublishedCanonicalTarget(normalized.member_class_type_id());
				if (const std::optional<TypeId> plain_owner = tryResolvePlainOwnerMemberSpecialization(table, owner); plain_owner.has_value()) {
					owner = *plain_owner;
				}
				if (isMigratableItaniumSpecialization(table, owner)) {
					appendItaniumMemberFunctionPointerTypeCodeWithCanonicalOwner(output, table, owner, normalized.function_signature());
					break;
				}
			}
		}
		const std::string_view class_name =
			getItaniumMemberPointerClassName(output, normalized);
		if (class_name.empty()) {
			throw InternalError(
				"Itanium name mangling: member function pointer missing declaring class");
		}
		appendItaniumMemberFunctionPointerTypeCode(
			output, class_name, normalized.function_signature());
		break;
	}
	case TypeCategory::Nullptr:
			// nullptr_t is encoded as 'Dn' in Itanium ABI
		output += "Dn";
		break;
	case TypeCategory::Auto:
	case TypeCategory::DeclTypeAuto:
		throw CompileError("Itanium name mangling: unresolved 'auto' type reached mangling");
	default:
		throw InternalError("Itanium name mangling: unknown type — cannot generate valid symbol");
	}
}

// Generate Itanium C++ ABI mangled name
// Format: _Z<function-name><parameter-types>
// For namespaced functions: _ZN<namespace-parts><function-name>E<parameter-types>
// For member functions: _ZN<class-name><function-name>E<parameter-types>
template <typename OutputType>
inline void generateItaniumMangledName(OutputType& output, std::string_view func_name, [[maybe_unused]] const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, bool is_variadic, StringHandle struct_name, std::span<const std::string_view> namespace_path,
	bool is_const_method, ReferenceQualifier function_ref_qualifier, ConstructorVariant constructor_variant, std::string_view destructor_marker) {
	setItaniumEnclosingOwnerFlag(output, struct_name, namespace_path);
	std::string_view struct_name_sv = StringTable::getStringView(struct_name);
	// Assignment is an operator code, not a source spelling: Itanium emits aS
	// without the length prefix used for ordinary unqualified names.
	const auto appendUnqualifiedName = [&](OutputType& name_output, std::string_view name) {
		if (name == "operator=") {
			name_output += "aS";
			return;
		}
		name_output += std::to_string(name.size());
		name_output += name;
	};
	// Start with _Z prefix
	output += "_Z";

	// Check if we have namespaces or struct (needs nested-name encoding)
	bool has_nested_name = struct_name.isValid() || !namespace_path.empty();

	// Special case: std namespace alone uses "St" directly without nested-name encoding
	bool is_std_only = namespace_path.size() == 1 && namespace_path[0] == "std" && !struct_name.isValid();

	if (has_nested_name && !is_std_only) {
		// Use nested-name encoding: _ZN...E
		output += 'N';
		// Const member function: emit 'K' CV-qualifier right after 'N' (Itanium ABI §5.1.8)
		if (is_const_method)
			output += 'K';
		if (function_ref_qualifier == ReferenceQualifier::LValueReference)
			output += 'R';
		else if (function_ref_qualifier == ReferenceQualifier::RValueReference)
			output += 'O';

		// Add namespace parts first (in order)
		for (const auto& ns : namespace_path) {
			// Anonymous namespaces are encoded as "_GLOBAL__N_1" per Itanium C++ ABI
			if (ns.empty()) {
				output += "12_GLOBAL__N_1";
				noteItaniumAnonymousNamespaceComponent(output);
			} else if (ns == "std") {
				// Special handling: std namespace uses "St" in Itanium C++ ABI
				output += "St";
			} else {
				output += std::to_string(ns.size());
				output += ns;
			}
		}

		// Add struct/class name if present. The owner name is expected to be relative to the
		// separately supplied namespace path, so `namespace_path=["ns"]` pairs with
		// `struct_name="Outer::Inner"` rather than `struct_name="ns::Outer::Inner"`.
		if (struct_name.isValid()) {
			// For nested classes, struct_name may contain "::" separators
			// We need to encode each component separately
			// e.g., "Outer::Inner" -> "5Outer5Inner", "std::simple" -> "St6simple"
			size_t start = 0;
			while (start < struct_name_sv.size()) {
				size_t end = struct_name_sv.find("::", start);
				if (end == std::string_view::npos) {
					end = struct_name_sv.size();
				}

				std::string_view component = struct_name_sv.substr(start, end - start);
				if (!component.empty()) {
					// Use "St" substitution for std namespace per Itanium C++ ABI
					if (component == "std") {
						output += "St";
					} else {
						output += std::to_string(component.size());
						output += component;
					}
				}

				start = (end == struct_name_sv.size()) ? end : end + 2;	 // Skip "::"
			}
		}

		// Add function name
		// Check for special constructors and destructors
		if (func_name.size() > 0 && func_name[0] == '~') {
			// Destructor variants: D0 = deleting, D1 = complete, D2 = base
			output += destructor_marker;
		} else if (struct_name.isValid()) {
			// For nested classes, struct_name might be "Outer::Inner"
			// Extract the last component to compare with func_name
			std::string_view class_name = struct_name_sv;
			auto last_colon = struct_name_sv.rfind("::");
			if (last_colon != std::string_view::npos) {
				class_name = struct_name_sv.substr(last_colon + 2);
			}

			// Check if this is a constructor (function name matches class name)
			if (func_name == class_name) {
				// Constructor: use C1 for complete constructor per Itanium C++ ABI
				// C1 = complete, C2 = base, C3 = allocating
				output += constructor_variant == ConstructorVariant::BaseObject ? "C2" : "C1";
			} else {
				appendUnqualifiedName(output, func_name);
			}
		} else {
			appendUnqualifiedName(output, func_name);
		}

		// End nested-name
		output += 'E';
	} else if (is_std_only) {
		// Special case: std namespace uses "St" prefix without nested-name encoding
		output += "St";
		appendUnqualifiedName(output, func_name);
	} else {
		appendUnqualifiedName(output, func_name);
	}

	// Add parameter types
	if (param_types.empty() && !is_variadic) {
		// No parameters - use 'v' for void parameter list
		output += 'v';
	} else {
		for (const auto& param : param_types) {
			appendItaniumTypeCode(output, param, true);	// true = is function parameter
		}

		// Handle variadic parameters
		if (is_variadic) {
			output += 'z';  // ellipsis
		}
	}
}

// Encode non-type template arguments in Itanium C++ ABI format
// Format: I<template-args>E where each arg is L<type><value>E
// For unsigned long: Lm<value>E (m = unsigned long in Itanium encoding)
template <typename OutputType>
inline void appendItaniumTemplateArgs(
	OutputType& output,
	std::span<const int64_t> non_type_args) {
	if (non_type_args.empty())
		return;

	output += 'I';  // Start template args
	for (int64_t arg : non_type_args) {
		// Encode as literal: L<type><value>E
		// Using 'm' for unsigned long (common for size_t indices)
		output += 'L';
		output += 'm';  // unsigned long
		output += std::to_string(static_cast<unsigned long>(arg));
		output += 'E';
	}
	output += 'E';  // End template args
}

// Encode TYPE template arguments in Itanium C++ ABI format
// Format: I<template-args>E where each type arg uses the standard type encoding
// For type template arguments like sum<int> -> I i E, sum<int, int> -> I i i E
template <typename OutputType>
inline void appendItaniumTypeTemplateArgs(
	OutputType& output,
	std::span<const TemplateTypeArg> type_args) {
	if (type_args.empty())
		return;

	output += 'I';  // Start template args
	for (auto arg : type_args) {
		arg = normalizeTemplateTypeArgForMangling(arg);
		if (arg.is_value) {
			// Non-type template argument (value)
			FlashCpp::NonTypeValueIdentity identity = arg.valueIdentity();
			output += 'L';
			// Use type code based on arg.category()
			switch (identity.valueTypeCategory()) {
			case TypeCategory::Int:
				output += 'i';
				break;
			case TypeCategory::UnsignedInt:
				output += 'j';
				break;
			case TypeCategory::Long:
				output += 'l';
				break;
			case TypeCategory::UnsignedLong:
				output += 'm';
				break;
			case TypeCategory::LongLong:
				output += 'x';
				break;
			case TypeCategory::UnsignedLongLong:
				output += 'y';
				break;
			case TypeCategory::Bool:
				output += 'b';
				break;
			case TypeCategory::Float:
				output += 'f';
				break;
			case TypeCategory::Double:
				output += 'd';
				break;
			case TypeCategory::LongDouble:
				output += 'e';
				break;
			case TypeCategory::Char:
				output += 'c';
				break;
			case TypeCategory::Nullptr:
				output += "Dn";
				break;
			case TypeCategory::MemberObjectPointer:
			case TypeCategory::MemberFunctionPointer:
				if (!appendItaniumMemberPointerTypeCode(output, identity)) {
					appendItaniumVendorExtendedTypeCode(
						output,
						identity.valueTypeCategory() == TypeCategory::MemberFunctionPointer
							? "flash_mfp_"
							: "flash_mop_",
						identity.hash());
				}
				break;
			case TypeCategory::Struct:
			case TypeCategory::UserDefined:
			case TypeCategory::TypeAlias:
			case TypeCategory::Enum: {
				if (identity.value_type_index.index() >= getTypeInfoCount()) {
					throw InternalError("Itanium name mangling: unknown struct/enum NTTP type index — cannot generate valid symbol");
				}
				const TypeInfo& type_info = getTypeInfo(identity.value_type_index);
				auto type_name = StringTable::getStringView(type_info.name());
				output += std::to_string(type_name.size());
				output += type_name;
				break;
			}
			default:
				throw InternalError("Itanium name mangling: unsupported non-type template argument category — cannot generate valid symbol");
			}
			if (identity.kind == FlashCpp::NonTypeValueIdentityKind::ObjectPointer &&
				identity.entity_name.isValid()) {
				// Itanium ABI: address-of external name → X ad L _Z <len><name> E E
				std::string_view entity = identity.entity_name.view();
				output += "XadL_Z";
				output += std::to_string(entity.size());
				output += entity;
				output += "EE";
			} else if (identity.kind == FlashCpp::NonTypeValueIdentityKind::Reference &&
				identity.entity_name.isValid()) {
				// Itanium ABI: external-name reference → X L _Z <len><name> E E
				std::string_view entity = identity.entity_name.view();
				output += "XL_Z";
				output += std::to_string(entity.size());
				output += entity;
				output += "EE";
			} else if (identity.kind == FlashCpp::NonTypeValueIdentityKind::MemberPointer &&
					   identity.isNullMemberPointer()) {
				// Null pointer-to-member literal
				output += "0";
			} else if (identity.kind == FlashCpp::NonTypeValueIdentityKind::FunctionPointer ||
				identity.kind == FlashCpp::NonTypeValueIdentityKind::MemberPointer ||
				identity.kind == FlashCpp::NonTypeValueIdentityKind::ObjectPointer ||
				identity.kind == FlashCpp::NonTypeValueIdentityKind::Reference) {
				// TODO(item-8): Encode FunctionPointer with full Itanium function-signature
				// mangling (XadL_Z<mangled-function>EE) once function-pointer NTTP evaluation
				// is implemented. MemberPointer value encoding still lacks a complete Itanium
				// external-name form for the covered semantic data, so keep the conservative
				// vendor-extended hash fallback until that wiring exists.
				const size_t identity_hash = identity.hash();
				output += "u";
				if (identity.kind == FlashCpp::NonTypeValueIdentityKind::FunctionPointer) {
					output += "fp";
				} else if (identity.kind == FlashCpp::NonTypeValueIdentityKind::MemberPointer) {
					output += "mp";
				}
				output += std::to_string(identity_hash);
			} else if (identity.kind == FlashCpp::NonTypeValueIdentityKind::Nullptr) {
				output += "0";
			} else if (identity.kind == FlashCpp::NonTypeValueIdentityKind::Floating) {
				if (identity.valueTypeCategory() == TypeCategory::Float) {
					appendHexNttpBits(output, static_cast<uint64_t>(identity.value) & 0xffffffffULL, 8);
				} else if (identity.valueTypeCategory() == TypeCategory::Double ||
						   identity.valueTypeCategory() == TypeCategory::LongDouble) {
					const size_t digits =
						identity.valueTypeCategory() == TypeCategory::LongDouble
							? std::max<size_t>(1, static_cast<size_t>(get_type_size_bits(TypeCategory::LongDouble) / 4))
							: 16;
					appendHexNttpBits(output, static_cast<uint64_t>(identity.value), digits);
				} else {
					throw CompileError("Itanium name mangling: floating NTTP identity has non-floating type");
				}
			} else {
				output += std::to_string(identity.value);
			}
			output += 'E';
		} else {
			// Type template argument - encode the type
			// Handle CV-qualifiers
			if (arg.cv_qualifier == CVQualifier::Const) {
				output += 'K';
			} else if (arg.cv_qualifier == CVQualifier::Volatile) {
				output += 'V';
			} else if (arg.cv_qualifier == CVQualifier::ConstVolatile) {
				output += 'K';
				output += 'V';
			}

			// Handle pointers
			for (size_t i = 0; i < arg.pointer_depth; ++i) {
				output += 'P';
			}

			// Handle references
			if (arg.is_rvalue_reference()) {
				output += 'O';  // rvalue reference
			} else if (arg.is_reference()) {
				output += 'R';  // lvalue reference
			}

			// Basic type code
			switch (arg.category()) {
			case TypeCategory::Void:
				output += 'v';
				break;
			case TypeCategory::Bool:
				output += 'b';
				break;
			case TypeCategory::Char:
				output += 'c';
				break;
			case TypeCategory::UnsignedChar:
				output += 'h';
				break;
			case TypeCategory::Short:
				output += 's';
				break;
			case TypeCategory::UnsignedShort:
				output += 't';
				break;
			case TypeCategory::Int:
				output += 'i';
				break;
			case TypeCategory::UnsignedInt:
				output += 'j';
				break;
			case TypeCategory::Long:
				output += 'l';
				break;
			case TypeCategory::UnsignedLong:
				output += 'm';
				break;
			case TypeCategory::LongLong:
				output += 'x';
				break;
			case TypeCategory::UnsignedLongLong:
				output += 'y';
				break;
			case TypeCategory::Float:
				output += 'f';
				break;
			case TypeCategory::Double:
				output += 'd';
				break;
			case TypeCategory::LongDouble:
				output += 'e';
				break;
			case TypeCategory::Struct:
			case TypeCategory::UserDefined:
			case TypeCategory::TypeAlias:
			case TypeCategory::Enum: {
					// For structs/classes/enums, use the type name from gTypeInfo
				if (arg.type_index.index() >= getTypeInfoCount()) {
					throw InternalError("Itanium name mangling: unknown struct/enum type index in template args — cannot generate valid symbol");
				}
				const TypeInfo& type_info = getTypeInfo(arg.type_index);
				auto struct_name = StringTable::getStringView(type_info.name());
				output += std::to_string(struct_name.size());
				output += struct_name;
				break;
			}
			case TypeCategory::Function:
			case TypeCategory::FunctionPointer: {
				if (!arg.hasFunctionSignature()) {
					throw InternalError(
						"Itanium name mangling: callable template argument missing function signature");
				}
				TypeSpecifierNode function_type =
					typeSpecifierFromTemplateTypeArgProjection(arg);
				appendItaniumTypeCode(output, function_type, false);
				break;
			}
			case TypeCategory::MemberFunctionPointer: {
				if (!arg.member_class_name.isValid()) {
					throw InternalError(
						"Itanium name mangling: member function pointer template argument missing declaring class");
				}
				if (!arg.hasFunctionSignature()) {
					throw InternalError("Itanium name mangling: MemberFunctionPointer template arg missing function signature");
				}
				appendItaniumMemberFunctionPointerTypeCode(
					output,
					resolveItaniumMemberPointerClassName(arg.member_class_name),
					arg.functionSignature());
				break;
			}
			default:
				throw InternalError("Itanium name mangling: unknown type in template args — cannot generate valid symbol");
			}
		}
	}
	output += 'E';  // End template args
}

// Generate Itanium mangled name with TYPE template arguments
// Used for template specializations like sum<int>, sum<int, int>
template <typename OutputType>
inline void generateItaniumMangledNameWithTypeTemplateArgs(OutputType& output, std::string_view func_name,
	[[maybe_unused]] const TypeSpecifierNode& return_type, std::span<const TypeSpecifierNode> param_types,
	std::span<const TemplateTypeArg> type_template_args, bool is_variadic, StringHandle struct_name, std::span<const std::string_view> namespace_path,
	bool is_const_method, ReferenceQualifier function_ref_qualifier) {
	setItaniumEnclosingOwnerFlag(output, struct_name, namespace_path);
	std::string_view struct_name_sv = StringTable::getStringView(struct_name);
	// Start with _Z prefix
	output += "_Z";

	// Check if we have namespaces or struct (needs nested-name encoding)
	bool has_nested_name = struct_name.isValid() || !namespace_path.empty();
	bool is_std_only = namespace_path.size() == 1 && namespace_path[0] == "std" && !struct_name.isValid();

	if (has_nested_name && !is_std_only) {
		// Use nested-name encoding: _ZN...E
		output += 'N';
		if (is_const_method)
			output += 'K';
		if (function_ref_qualifier == ReferenceQualifier::LValueReference)
			output += 'R';
		else if (function_ref_qualifier == ReferenceQualifier::RValueReference)
			output += 'O';

		// Add namespace parts
		for (const auto& ns : namespace_path) {
			if (ns.empty()) {
				output += "12_GLOBAL__N_1";
				noteItaniumAnonymousNamespaceComponent(output);
			} else if (ns == "std") {
				output += "St";
			} else {
				output += std::to_string(ns.size());
				output += ns;
			}
		}

		// Add struct name if present
		if (struct_name.isValid()) {
			size_t start = 0;
			while (start < struct_name_sv.size()) {
				size_t end = struct_name_sv.find("::", start);
				if (end == std::string_view::npos)
					end = struct_name_sv.size();
				std::string_view component = struct_name_sv.substr(start, end - start);
				if (!component.empty()) {
					// Use "St" substitution for std namespace per Itanium C++ ABI
					if (component == "std") {
						output += "St";
					} else {
						output += std::to_string(component.size());
						output += component;
					}
				}
				start = (end == struct_name_sv.size()) ? end : end + 2;
			}
		}

		// Add function name with type template args
		output += std::to_string(func_name.size());
		output += func_name;

		// Add type template arguments after function name
		appendItaniumTypeTemplateArgs(output, type_template_args);

		// End nested-name
		output += 'E';
	} else if (is_std_only) {
		output += "St";
		output += std::to_string(func_name.size());
		output += func_name;
		appendItaniumTypeTemplateArgs(output, type_template_args);
	} else {
		// Simple function name with type template args
		output += std::to_string(func_name.size());
		output += func_name;
		appendItaniumTypeTemplateArgs(output, type_template_args);
	}

	// Add parameter types
	if (param_types.empty() && !is_variadic) {
		output += 'v';
	} else {
		for (const auto& param : param_types) {
			appendItaniumTypeCode(output, param, true);
		}
		if (is_variadic) {
			output += 'z';
		}
	}
}

// Generate Itanium mangled name with non-type template arguments
// Used for template specializations like get<0>, get<1>
template <typename OutputType>
inline void generateItaniumMangledNameWithTemplateArgs(OutputType& output, std::string_view func_name,
	[[maybe_unused]] const TypeSpecifierNode& return_type, std::span<const TypeSpecifierNode> param_types,
	std::span<const int64_t> non_type_template_args, bool is_variadic, StringHandle struct_name, std::span<const std::string_view> namespace_path,
	bool is_const_method, ReferenceQualifier function_ref_qualifier) {
	setItaniumEnclosingOwnerFlag(output, struct_name, namespace_path);
	std::string_view struct_name_sv = StringTable::getStringView(struct_name);
	// Start with _Z prefix
	output += "_Z";

	// Check if we have namespaces or struct (needs nested-name encoding)
	bool has_nested_name = struct_name.isValid() || !namespace_path.empty();
	bool is_std_only = namespace_path.size() == 1 && namespace_path[0] == "std" && !struct_name.isValid();

	if (has_nested_name && !is_std_only) {
		// Use nested-name encoding: _ZN...E
		output += 'N';
		if (is_const_method)
			output += 'K';
		if (function_ref_qualifier == ReferenceQualifier::LValueReference)
			output += 'R';
		else if (function_ref_qualifier == ReferenceQualifier::RValueReference)
			output += 'O';

		// Add namespace parts
		for (const auto& ns : namespace_path) {
			if (ns.empty()) {
				output += "12_GLOBAL__N_1";
				noteItaniumAnonymousNamespaceComponent(output);
			} else if (ns == "std") {
				output += "St";
			} else {
				output += std::to_string(ns.size());
				output += ns;
			}
		}

		// Add struct name if present
		if (struct_name.isValid()) {
			size_t start = 0;
			while (start < struct_name_sv.size()) {
				size_t end = struct_name_sv.find("::", start);
				if (end == std::string_view::npos)
					end = struct_name_sv.size();
				std::string_view component = struct_name_sv.substr(start, end - start);
				if (!component.empty()) {
					// Use "St" substitution for std namespace per Itanium C++ ABI
					if (component == "std") {
						output += "St";
					} else {
						output += std::to_string(component.size());
						output += component;
					}
				}
				start = (end == struct_name_sv.size()) ? end : end + 2;
			}
		}

		// Add function name with template args
		output += std::to_string(func_name.size());
		output += func_name;

		// Add template arguments after function name
		appendItaniumTemplateArgs(output, non_type_template_args);

		// End nested-name
		output += 'E';
	} else if (is_std_only) {
		output += "St";
		output += std::to_string(func_name.size());
		output += func_name;
		appendItaniumTemplateArgs(output, non_type_template_args);
	} else {
		// Simple function name with template args
		output += std::to_string(func_name.size());
		output += func_name;
		appendItaniumTemplateArgs(output, non_type_template_args);
	}

	// Add parameter types
	if (param_types.empty() && !is_variadic) {
		output += 'v';
	} else {
		for (const auto& param : param_types) {
			appendItaniumTypeCode(output, param, true);
		}
		if (is_variadic) {
			output += 'z';
		}
	}
}

template <typename OutputType>
inline void generateItaniumMangledName(OutputType& output, std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, bool is_variadic, StringHandle struct_name, std::span<const std::string_view> namespace_path,
	bool is_const_method, ReferenceQualifier function_ref_qualifier, ConstructorVariant constructor_variant) {
	generateItaniumMangledName(output, func_name, return_type, param_types, is_variadic, struct_name, namespace_path,
		is_const_method, function_ref_qualifier, constructor_variant, "D1");
}

template <typename OutputType>
inline void generateItaniumMangledName(OutputType& output, std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, bool is_variadic, StringHandle struct_name, std::span<const std::string_view> namespace_path,
	bool is_const_method, ConstructorVariant constructor_variant) {
	generateItaniumMangledName(output, func_name, return_type, param_types, is_variadic, struct_name, namespace_path,
		is_const_method, ReferenceQualifier::None, constructor_variant);
}

template <typename OutputType>
inline void generateItaniumMangledNameWithTemplateArgs(OutputType& output, std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, std::span<const int64_t> non_type_template_args, bool is_variadic, StringHandle struct_name,
	std::span<const std::string_view> namespace_path, bool is_const_method) {
	generateItaniumMangledNameWithTemplateArgs(output, func_name, return_type, param_types, non_type_template_args, is_variadic,
		struct_name, namespace_path, is_const_method, ReferenceQualifier::None);
}

template <typename OutputType>
inline void generateItaniumMangledNameWithTypeTemplateArgs(OutputType& output, std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, std::span<const TemplateTypeArg> type_template_args, bool is_variadic, StringHandle struct_name,
	std::span<const std::string_view> namespace_path, bool is_const_method) {
	generateItaniumMangledNameWithTypeTemplateArgs(output, func_name, return_type, param_types,
		type_template_args, is_variadic, struct_name, namespace_path, is_const_method, ReferenceQualifier::None);
}

// Overload for param_nodes (extracts types from DeclarationNodes)
template <typename OutputType>
inline void generateItaniumMangledName(OutputType& output, std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const ASTNode> param_nodes, bool is_variadic, StringHandle struct_name, std::span<const std::string_view> namespace_path,
	bool is_const_method, ReferenceQualifier function_ref_qualifier, ConstructorVariant constructor_variant) {
	// Extract parameter types from param_nodes
	std::vector<TypeSpecifierNode> param_types;
	param_types.reserve(param_nodes.size());
	for (const auto& param : param_nodes) {
		const DeclarationNode& param_decl = param.as<DeclarationNode>();
		param_types.push_back(param_decl.type_specifier_node());
	}

	// Use the main implementation
	generateItaniumMangledName(output, func_name, return_type, param_types, is_variadic, struct_name,
		namespace_path, is_const_method, function_ref_qualifier, constructor_variant);
}

template <typename OutputType>
inline void generateItaniumMangledName(OutputType& output, std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const ASTNode> param_nodes, bool is_variadic, StringHandle struct_name, std::span<const std::string_view> namespace_path,
	bool is_const_method, ConstructorVariant constructor_variant) {
	generateItaniumMangledName(output, func_name, return_type, param_nodes, is_variadic, struct_name, namespace_path,
		is_const_method, ReferenceQualifier::None, constructor_variant);
}

enum class MsvcTypeUse : uint8_t { Type, Parameter, Result, Pointee, TemplateArgument };
// MSVC data-symbol storage class codes: private/protected/public static data
// members, namespace-scope objects, and function-local statics respectively.
enum class MsvcDataSymbolKind : uint8_t { PrivateStatic = 0, ProtectedStatic = 1, PublicStatic = 2, Global = 3, StaticLocal = 4 };
// Offsets from the private, protected, and public member function codes.
enum class MsvcMemberFunctionKind : uint8_t { NonVirtual = 0, Static = 2, Virtual = 4 };
enum class MsvcAdjustingThunkKind : uint8_t { NamedMember, Assignment, DeletingDestructor };

// A symbol owns two independent, ten-slot back-reference tables. A callable's
// parameters share the enclosing symbol's table, including those in its return type.
struct MsvcDataSymbolTestAccess;

class MsvcManglingCtx {
	friend struct MsvcDataSymbolTestAccess;

	// Data-symbol types and template arguments spell the unnamed-namespace
	// source name published on FrontendContext; other symbols keep their pinned
	// spellings. Save and restore so a re-entrant emission cannot clear an outer scope.
	class ScopedAnonymousTypeComponents {
	public:
		explicit ScopedAnonymousTypeComponents(MsvcManglingCtx& ctx)
			: ctx_(ctx), previous_(ctx.append_anonymous_namespace_type_components_) {
			ctx_.append_anonymous_namespace_type_components_ = true;
		}
		~ScopedAnonymousTypeComponents() {
			ctx_.append_anonymous_namespace_type_components_ = previous_;
		}
	private:
		MsvcManglingCtx& ctx_;
		bool previous_;
	};

public:
	MsvcManglingCtx(StringBuilder& output, CanonicalTypeTable& table, bool use_canonical_signature)
		: output_(output), table_(table), use_canonical_signature_(use_canonical_signature) {}

	TypeId tryImportEncodableOwner(const TypeInfo& owner) {
		return tryImportSpecialMemberOwner(owner);
	}

	~MsvcManglingCtx() {
		while (!template_scopes_.empty()) {
			template_scopes_.back().builder.reset();
			template_scopes_.pop_back();
		}
	}

	void appendFunctionHead(std::string_view name, std::string_view owner, std::span<const std::string_view> namespaces,
		bool is_const, ReferenceQualifier ref, bool is_static) {
		out() += '?';
		if (!owner.empty()) {
			const size_t separator = name.rfind("::");
			appendName(name.substr(separator == std::string_view::npos ? 0 : separator + 2));
			appendQualifiedName(owner);
			out() += '@';
			if (is_static) {
				out() += "SA";
			} else {
				appendMsvcMemberFunctionNameQualifierCode(out(), is_const, ref);
			}
			return;
		}
		if (namespaces.empty() && name == "operator new") {
			out() += "?2";
		} else if (namespaces.empty() && name == "operator delete") {
			out() += "?3";
		} else if (namespaces.empty() && name == "operator new[]") {
			out() += "?_U";
		} else if (namespaces.empty() && name == "operator delete[]") {
			out() += "?_V";
		} else {
			appendName(name);
		}
		for (auto it = namespaces.rbegin(); it != namespaces.rend(); ++it) {
			appendName(*it);
		}
		out() += "@YA";
	}

	// Special-member codes do not occupy a name back-reference slot. The
	// canonical owner overload is the authority for migrated special members.
	bool tryAppendSpecialMemberHead(std::string_view code, TypeId type, AccessSpecifier access, ReferenceQualifier ref, CVQualifier cv,
		CallingConvention calling_convention, MsvcMemberFunctionKind kind) {
		if (!type) {
			return false;
		}
		out() += code;
		appendMemberOwnerAndQualifiers(type, access, ref, cv, calling_convention, kind);
		return true;
	}

	bool tryAppendSpecialMemberHead(std::string_view code, const TypeInfo& owner, AccessSpecifier access, ReferenceQualifier ref, CVQualifier cv,
		CallingConvention calling_convention, MsvcMemberFunctionKind kind) {
		return tryAppendSpecialMemberHead(code, tryImportSpecialMemberOwner(owner), access, ref, cv, calling_convention, kind);
	}

	bool tryAppendConstructorTemplateHead(const TypeInfo& owner, AccessSpecifier access, std::span<const TemplateParameterNode> parameters,
		std::span<const TemplateBindingSnapshot> bindings) {
		if (parameters.size() != bindings.size()) {
			return false;
		}
		const TypeId type = tryImportSpecialMemberOwner(owner);
		if (!type) {
			return false;
		}

		// The template arguments use the initially empty back-reference tables.
		// Start fresh for the owner and signature after emitting the template-id.
		out() += "??$?0";
		if (!tryAppendConstructorTemplateArguments(parameters, bindings)) {
			out().reset();
			return false;
		}
		symbol_references_.names.clear();
		symbol_references_.parameters.clear();
		out() += '@';
		appendMemberOwnerAndQualifiers(type, access, ReferenceQualifier::None, CVQualifier::None, CallingConvention::Default,
			MsvcMemberFunctionKind::NonVirtual);
		return true;
	}

	bool tryAppendAdjustingThunkHead(MsvcAdjustingThunkKind kind, std::string_view name, const TypeInfo& owner, AccessSpecifier access, int64_t offset,
		ReferenceQualifier ref, CVQualifier cv, CallingConvention calling_convention) {
		const TypeId type = tryImportSpecialMemberOwner(owner);
		if (!type) {
			return false;
		}
		switch (kind) {
		case MsvcAdjustingThunkKind::NamedMember:
			out() += '?';
			appendName(name);
			break;
		case MsvcAdjustingThunkKind::Assignment:
			out() += "??4";
			break;
		case MsvcAdjustingThunkKind::DeletingDestructor:
			out() += "??_E";
			break;
		}
		std::vector<Work> pending;
		appendNominal(pending, type, false);
		emitWorklist(pending);
		out() += access == AccessSpecifier::Private ? 'G' : (access == AccessSpecifier::Protected ? 'O' : 'W');
		appendMsvcUnsignedNumber(out(), static_cast<uint32_t>(offset));
		appendMsvcThisQualifierCode(out(), ref, cv);
		appendMsvcCallingConventionCode(out(), calling_convention);
		return true;
	}

	// MSVC function-template head: ??$Name@Args@Owner@@<this-qualifiers>. The
	// template-id owns a fresh back-reference scope; its completed spelling is
	// copied into the symbol without entering the symbol's name table, matching
	// the owner and signature tables that follow it.
	bool tryAppendFunctionTemplateHead(StringHandle primary_name, std::span<const TemplateTypeArg> args, const TypeInfo* owner_info,
		std::span<const std::string_view> namespaces, bool is_const, ReferenceQualifier ref, bool is_static) {
		return tryAppendFunctionTemplateHeadImpl(primary_name, args, {}, owner_info, namespaces, is_const, ref, is_static);
	}

	bool tryAppendFunctionTemplateHeadWithParameters(StringHandle primary_name, std::span<const TemplateTypeArg> args,
		std::span<const TemplateParameterNode> parameters, const TypeInfo* owner_info, std::span<const std::string_view> namespaces, bool is_const,
		ReferenceQualifier ref, bool is_static) {
		return tryAppendFunctionTemplateHeadImpl(primary_name, args, parameters, owner_info, namespaces, is_const, ref, is_static);
	}

	bool tryAppendFunctionTemplateHeadImpl(StringHandle primary_name, std::span<const TemplateTypeArg> args,
		std::span<const TemplateParameterNode> parameters, const TypeInfo* owner_info, std::span<const std::string_view> namespaces, bool is_const,
		ReferenceQualifier ref, bool is_static) {
		const OverloadableOperator operator_kind = overloadableOperatorFromFunctionName(primary_name.view());
		if (!tryAppendFunctionTemplateId(primary_name, args, parameters, msvcFunctionTemplateNameCode(primary_name, operator_kind))) {
			return false;
		}
		if (owner_info != nullptr) {
			appendQualifiedName(getQualifiedTypeInfoName(*owner_info));
			out() += '@';
			if (is_static) {
				out() += "SA";
			} else {
				appendMsvcMemberFunctionNameQualifierCode(out(), is_const, ref);
			}
			return true;
		}
		for (auto it = namespaces.rbegin(); it != namespaces.rend(); ++it) {
			appendName(*it);
		}
		out() += "@YA";
		return true;
	}

	bool tryAppendCanonicalMemberFunctionTemplateHead(StringHandle primary_name, std::span<const TemplateTypeArg> args,
		std::span<const TemplateParameterNode> parameters, const TypeInfo& owner, const StructMemberFunction& member, const FunctionDeclarationNode& function) {
		const TypeId owner_type = tryImportSpecialMemberOwner(owner);
		// Class-template replay can register the primary as an ordinary member.
		const OverloadableOperator spelled_operator = overloadableOperatorFromFunctionName(primary_name.view());
		const auto operator_kind = !msvcOperatorNameCode(spelled_operator).empty() ? spelled_operator : member.operator_kind;
		if (!owner_type || !tryAppendFunctionTemplateId(primary_name, args, parameters, msvcFunctionTemplateNameCode(primary_name, operator_kind))) {
			return false;
		}
		const CVQualifier cv = memberFunctionCV(function);
		const auto kind = function.is_static() ? MsvcMemberFunctionKind::Static : MsvcMemberFunctionKind::NonVirtual;
		appendMemberOwnerAndQualifiers(owner_type, member.access, function.function_reference_qualifier(), cv, function.calling_convention(), kind);
		return true;
	}

	void appendSyntaxType(const TypeSpecifierNode& syntax, MsvcTypeUse use) {
		if (!use_canonical_signature_) {
			appendLegacySyntaxType(syntax, use);
			return;
		}
		// An ordered pointer declarator carries its Microsoft ABI cv spelling.
		// Flat parameters still use the redeclaration-adjusted qualifiers.
		const bool adjust = use == MsvcTypeUse::Parameter && !syntax.has_ordered_declarator() && !hasCanonicalCallableShape(syntax);
		TypeSpecifierNode normalized = normalizeTypeSpecifierForMangling(adjust ? syntax.without_top_level_cv() : syntax);
		plain_owner_types_.clear();
		const auto type = tryImportEncodableSyntaxType(normalized);
		if (!type) {
			appendLegacySyntaxType(syntax, use);
			return;
		}
		encode(*type, use);
	}

	void appendFunctionEnd(bool empty, bool variadic, bool is_noexcept) {
		out() += variadic ? 'Z' : (empty ? 'X' : '@');
		out() += is_noexcept ? "_E" : "Z";
	}

	// Encode one data symbol from published declaration and canonical identity.
	// The owner is a class specialization TypeId or a namespace handle; variable
	// template arguments, when present, are stored on the canonical argument
	// list of template_arguments_owner.
	bool tryAppendDataSymbol(std::string_view primary_name, TypeId template_arguments_owner, TypeId owner_type, NamespaceHandle owner_namespace,
		MsvcDataSymbolKind storage_kind, TypeId data_type) {
		return tryAppendDataSymbolImpl(primary_name, template_arguments_owner, owner_type, owner_namespace, storage_kind, data_type, []() {});
	}

private:
	template <typename AfterTemplateScopePush>
	bool tryAppendDataSymbolImpl(std::string_view primary_name, TypeId template_arguments_owner, TypeId owner_type, NamespaceHandle owner_namespace,
		MsvcDataSymbolKind storage_kind, TypeId data_type, AfterTemplateScopePush&& after_template_scope_push) {
		if (primary_name.empty() || !data_type) {
			return false;
		}
		if (owner_type) {
			if (!canEncode(owner_type)) {
				return false;
			}
		} else if (!owner_namespace.isValid() ||
			(hasAnonymousNamespaceComponent(owner_namespace) && tryGetMsvcAnonymousNamespaceComponent(owner_namespace).empty())) {
			return false;
		}
		if (template_arguments_owner && !canEncodeTemplateArgumentRefs(template_arguments_owner)) {
			return false;
		}
		if (!canEncode(data_type)) {
			return false;
		}
		try {
			const ScopedAnonymousTypeComponents anonymous_type_components(*this);
			if (template_arguments_owner) {
				if (!tryAppendDataTemplateId(primary_name, template_arguments_owner, after_template_scope_push)) {
					return false;
				}
			} else {
				output_ += '?';
				appendName(primary_name);
			}
			if (owner_type) {
				std::vector<Work> pending;
				appendNominal(pending, publishedNominalType(owner_type), false);
				emitWorklist(pending);
			} else {
				appendNamespacePathFromHandle(owner_namespace, requiredMsvcAnonymousNamespaceComponent(owner_namespace));
				output_ += '@';
			}
			output_ += static_cast<char>('0' + static_cast<int>(storage_kind));
			appendDataVariableType(data_type);
			return true;
		} catch (const InternalError&) {
			while (!template_scopes_.empty()) {
				template_scopes_.back().builder.reset();
				template_scopes_.pop_back();
			}
			return false;
		}
	}

	bool canEncodeTemplateTemplateArgument(TypeId argument) {
		return table_.templateArgumentKind(argument) == CanonicalTemplateArgKind::Template &&
			tryGetPublishedTemplateTemplateArgumentName(table_.templateArgumentTemplate(argument),
				table_.templateArgumentTemplateOwner(argument)).has_value();
	}

	bool tryAppendTemplateTemplateArgument(TypeId argument) {
		if (table_.templateArgumentKind(argument) != CanonicalTemplateArgKind::Template) {
			return false;
		}
		const std::optional<CanonicalTemplateTemplateArgumentName> resolved =
			tryGetPublishedTemplateTemplateArgumentName(table_.templateArgumentTemplate(argument),
				table_.templateArgumentTemplateOwner(argument));
		if (!resolved.has_value()) {
			return false;
		}
		if (resolved->is_alias_template) {
			out() += "$$Y";
		} else {
			out() += resolved->msvc_tag;
		}
		appendName(resolved->template_name);
		if (resolved->owner_specialization) {
			// The emitted owner template-id already carries its terminator.
			template_scopes_.emplace_back();
			std::vector<Work> pending;
			appendNominal(pending, resolved->owner_specialization, false);
			emitWorklist(pending);
			const std::string owner_component(out().preview());
			out().reset();
			template_scopes_.pop_back();
			out() += owner_component;
			auto& names = references().names;
			if (std::find(names.begin(), names.end(), owner_component) == names.end() && names.size() < 10) {
				names.emplace_back(owner_component);
			}
		} else {
			for (auto it = resolved->components.rbegin(); it != resolved->components.rend(); ++it) {
				appendName(*it);
			}
			out() += '@';
		}
		return true;
	}

	bool canEncodeTemplateArgumentRefs(TypeId arguments_owner) {
		const CanonicalTypeNode node = table_.node(arguments_owner);
		if (node.kind != CanonicalTypeKind::TemplateSpecialization && node.kind != CanonicalTypeKind::AliasTemplateSpecialization) {
			return false;
		}
		for (TypeId arg = table_.templateSpecializationArguments(arguments_owner); arg; arg = table_.templateArgumentNext(arg)) {
			const auto kind = table_.templateArgumentKind(arg);
			if (kind == CanonicalTemplateArgKind::Type) {
				if (!canEncode(table_.templateArgumentType(arg))) {
					return false;
				}
				continue;
			}
			if (kind == CanonicalTemplateArgKind::Template) {
				if (!canEncodeTemplateTemplateArgument(arg)) {
					return false;
				}
				continue;
			}
			if (kind != CanonicalTemplateArgKind::Value ||
				(!classTemplateArgumentNumber(arg) && !canEncodeTemplateAddress(arg))) {
				return false;
			}
		}
		return true;
	}

	template <typename AfterTemplateScopePush>
	bool tryAppendDataTemplateId(std::string_view primary_name, TypeId arguments_owner, AfterTemplateScopePush&& after_template_scope_push) {
		output_ += "??$";
		template_scopes_.emplace_back();
		appendName(primary_name);
		after_template_scope_push();
		std::vector<Work> pending;
		if (const TypeId args = table_.templateSpecializationArguments(arguments_owner)) {
			pending.push_back({args, Action::TemplateArguments, MsvcTypeUse::TemplateArgument});
		}
		emitWorklist(pending);
		out() += '@';
		const std::string template_id(out().preview());
		out().reset();
		template_scopes_.pop_back();
		output_.append(template_id);
		StringBuilder component_builder;
		component_builder.append("?$");
		if (!template_id.empty() && template_id.back() == '@') {
			component_builder.append(std::string_view(template_id).substr(0, template_id.size() - 1));
		} else {
			component_builder.append(template_id);
		}
		const std::string component(component_builder.commit());
		auto& names = references().names;
		if (std::find(names.begin(), names.end(), component) == names.end() && names.size() < 10) {
			names.emplace_back(component);
		}
		return true;
	}

	void appendDataVariableType(TypeId type) {
		TypeId base = type;
		CVQualifier root_cv = CVQualifier::None;
		while (table_.node(base).kind == CanonicalTypeKind::Qualified) {
			root_cv |= table_.node(base).qualifiers;
			base = table_.node(base).child;
		}
		auto effectiveElementCv = [&](TypeId element) {
			CVQualifier cv = CVQualifier::None;
			TypeId current = element;
			while (true) {
				const CanonicalTypeNode node = table_.node(current);
				if (node.kind == CanonicalTypeKind::Qualified) {
					cv |= node.qualifiers;
					current = node.child;
					continue;
				}
				if (node.kind == CanonicalTypeKind::Array) {
					current = node.child;
					continue;
				}
				break;
			}
			return cv;
		};
		const CanonicalTypeKind kind = table_.node(base).kind;
		if (kind == CanonicalTypeKind::Pointer || kind == CanonicalTypeKind::LValueReference || kind == CanonicalTypeKind::RValueReference ||
			kind == CanonicalTypeKind::MemberObjectPointer || kind == CanonicalTypeKind::MemberFunctionPointer) {
			encode(type, MsvcTypeUse::Type);
			out() += 'E';
			if (kind == CanonicalTypeKind::MemberObjectPointer || kind == CanonicalTypeKind::MemberFunctionPointer) {
				TypeId pointee = table_.node(base).child;
				CVQualifier member_cv = CVQualifier::None;
				while (table_.node(pointee).kind == CanonicalTypeKind::Qualified) {
					member_cv |= table_.node(pointee).qualifiers;
					pointee = table_.node(pointee).child;
				}
				if (kind == CanonicalTypeKind::MemberFunctionPointer && table_.node(pointee).kind == CanonicalTypeKind::Function) {
					member_cv |= table_.node(pointee).qualifiers;
				}
				out() += static_cast<char>('Q' + static_cast<uint8_t>(member_cv));
				std::vector<Work> pending;
				appendNominal(pending, table_.memberPointerOwner(base), false);
				emitWorklist(pending);
			} else {
				appendCVQualifier(out(), effectiveElementCv(table_.node(base).child));
			}
			return;
		}
		if (kind == CanonicalTypeKind::Array) {
			TypeId element = table_.node(base).child;
			TypeId element_base = element;
			while (table_.node(element_base).kind == CanonicalTypeKind::Qualified) {
				element_base = table_.node(element_base).child;
			}
			const CVQualifier element_cv = effectiveElementCv(element) | root_cv;
			out() += static_cast<char>('P' + static_cast<uint8_t>(element_cv));
			if (table_.node(element_base).kind == CanonicalTypeKind::Array) {
				out() += 'A';
				std::vector<Work> pending;
				appendArray(pending, element_base, MsvcTypeUse::Type);
				emitWorklist(pending);
				out() += 'A';
			} else {
				appendCVQualifier(out(), element_cv);
				encode(element, MsvcTypeUse::Type);
				appendCVQualifier(out(), element_cv);
			}
			return;
		}
		encode(type, MsvcTypeUse::Type);
		appendCVQualifier(out(), root_cv);
	}

	enum class Action : uint8_t {
		Type, Parameters, RememberParameter, MemberFunction, FunctionEnd, TemplateArguments, NameComponent, TemplateEnd, TemplateNamespace,
	};
	struct Work {
		TypeId type;
		Action action;
		MsvcTypeUse use;
		size_t output_start = 0;
	};

	struct BackReferences {
		std::vector<std::string> names;
		std::vector<TypeId> parameters;
	};

	struct TemplateScope {
		StringBuilder builder{gTemporaryChunkedStringAllocator};
		BackReferences references;
	};

	StringBuilder& out() {
		return template_scopes_.empty() ? output_ : template_scopes_.back().builder;
	}

	BackReferences& references() {
		return template_scopes_.empty() ? symbol_references_ : template_scopes_.back().references;
	}

	TypeId tryImportSpecialMemberOwner(const TypeInfo& owner) {
		CanonicalTypeTransaction transaction(table_);
		const auto imported = importCanonicalClassTypeInfo(table_, owner);
		if (imported.status != CanonicalTypeImportStatus::Supported) {
			return {};
		}
		const TypeId type = resolvePublishedCanonicalOwner(table_, imported.type);
		if (!canEncode(type)) {
			return {};
		}
		transaction.commit();
		return type;
	}

	void appendMemberOwnerAndQualifiers(TypeId type, AccessSpecifier access, ReferenceQualifier ref, CVQualifier cv,
		CallingConvention calling_convention, MsvcMemberFunctionKind kind) {
		std::vector<Work> pending;
		appendNominal(pending, type, false);
		emitWorklist(pending);
		const char function_class = access == AccessSpecifier::Private ? 'A' : (access == AccessSpecifier::Protected ? 'I' : 'Q');
		out() += static_cast<char>(function_class + static_cast<uint8_t>(kind));
		if (kind != MsvcMemberFunctionKind::Static) {
			appendMsvcThisQualifierCode(out(), ref, cv);
		}
		appendMsvcCallingConventionCode(out(), calling_convention);
	}

	bool tryAppendFunctionTemplateId(StringHandle primary_name, std::span<const TemplateTypeArg> args, std::span<const TemplateParameterNode> parameters,
		std::string_view name_code) {
		out() += "??$";
		template_scopes_.emplace_back();
		if (name_code.empty()) {
			appendName(primary_name.view());
		} else {
			out() += name_code;
		}
		const bool encoded = parameters.empty() ? tryAppendFunctionTemplateArguments(args)
												: tryAppendFunctionTemplateArguments(args, parameters);
		if (!encoded) {
			out().reset();
			template_scopes_.pop_back();
			output_.reset();
			return false;
		}
		out() += '@';
		const std::string template_id(out().preview());
		out().reset();
		template_scopes_.pop_back();
		output_.append(template_id);
		return true;
	}

	std::optional<TypeId> tryImportEncodableSyntaxType(TypeSpecifierNode& syntax) {
		tryBindPublishedTypeEntity(syntax);
		CanonicalTypeTransaction transaction(table_);
		const auto type = importSyntaxType(syntax);
		if (!type || !canEncode(*type)) {
			return std::nullopt;
		}
		transaction.commit();
		return type;
	}

	bool tryAppendConstructorTemplateArguments(std::span<const TemplateParameterNode> parameters, std::span<const TemplateBindingSnapshot> bindings) {
		for (size_t i = 0; i < parameters.size(); ++i) {
			const auto& parameter = parameters[i];
			const auto& binding = bindings[i];
			if ((parameter.kind() != TemplateParameterKind::Type && parameter.kind() != TemplateParameterKind::NonType) ||
				binding.name != parameter.nameHandle() || binding.kind != parameter.kind() ||
				binding.is_pack != parameter.is_variadic() || (!binding.is_pack && binding.args.size() != 1)) {
				return false;
			}
			if (binding.is_pack && i > 0 && bindings[i - 1].is_pack) {
				out() += "$$Z";
			}
			if (binding.args.empty()) {
				out() += parameter.kind() == TemplateParameterKind::Type ? "$$V" : "$S";
			}
			for (const auto& arg : binding.args) {
				if (parameter.kind() == TemplateParameterKind::NonType) {
					if (!arg.is_value || !tryAppendTemplateValueArgument(toTemplateTypeArg(arg), &parameter)) {
						return false;
					}
					continue;
				}
				auto syntax = makeTypeSpecifierFromTemplateArgInfo(arg, Token{});
				if (!syntax) {
					return false;
				}
				const auto type = tryImportEncodableSyntaxType(*syntax);
				if (!type) {
					return false;
				}
				encode(*type, MsvcTypeUse::TemplateArgument);
			}
		}
		return true;
	}

	std::optional<int64_t> nullPointerNumber(TypeId type) {
		const CanonicalTypeKind kind = table_.node(type).kind;
		if (kind == CanonicalTypeKind::Pointer || kind == CanonicalTypeKind::MemberFunctionPointer) {
			return 0;
		}
		if (kind != CanonicalTypeKind::MemberObjectPointer) {
			return std::nullopt;
		}
		const TypeId owner = resolvePublishedCanonicalOwner(table_, table_.memberPointerOwner(type));
		if (!table_.hasRecordProperties(owner) || !table_.hasVirtualBaseSchema(owner)) {
			return std::nullopt;
		}
		// A vptr or virtual-base representation keeps offset zero distinct from a data member.
		const auto facts = table_.recordProperties(owner).facts;
		return hasCanonicalRecordFact(facts, CanonicalRecordFacts::Polymorphic) || table_.virtualBaseCount(owner) != 0 ? 0 : -1;
	}

	std::optional<int64_t> classTemplateArgumentNumber(TypeId argument) {
		const auto value = table_.node(table_.templateArgumentValue(argument));
		if (value.kind == CanonicalTypeKind::IntegralValue) {
			return static_cast<int64_t>(value.array_extent);
		}
		return value.kind == CanonicalTypeKind::NullPointerValue ? nullPointerNumber(value.child) : std::nullopt;
	}

	// The parameter can add qualifiers. The decorated object name uses the
	// builtin type and the cv qualifiers of the published target declaration.
	TypeId unqualifiedTemplateObjectType(TypeId pointer) {
		return table_.withoutTopLevelQualifiers(table_.node(pointer).child);
	}

	bool canEncodeTemplateAddress(TypeId argument) {
		const auto value = table_.node(table_.templateArgumentValue(argument));
		const auto target = tryGetTemplateAddressTarget(table_, value);
		if (!target || hasAnonymousNamespaceComponent(target->ns)) {
			return false;
		}
		if (target->function) {
			const auto function = table_.node(target->function);
			if (table_.node(function.child).kind != CanonicalTypeKind::Builtin || hasCanonicalTypeNodeFlag(function.flags, CanonicalTypeNodeFlags::NoexceptFunction)) {
				return false;
			}
		}
		const TypeId owner = target->declaring_class;
		if (!owner) {
			return target->function || table_.node(unqualifiedTemplateObjectType(value.child)).kind == CanonicalTypeKind::Builtin;
		}
		// Inheritance and virtual dispatch may require adjustment fields or a thunk.
		const StructTypeInfo* record = tryResolveCanonicalMemberPointerOwnerRecord(table_, owner);
		if (!record || !record->base_classes.empty()) {
			return false;
		}
		if (target->function) {
			const auto& method = record->member_functions[unpackMemberFunctionPointerValueOrdinal(value.array_extent)];
			return !method.is_virtual && method.access == AccessSpecifier::Public;
		}
		return true;
	}

	void appendTemplateAddress(std::vector<Work>& pending, TypeId argument) {
		const auto value = table_.node(table_.templateArgumentValue(argument));
		const auto target = tryGetTemplateAddressTarget(table_, value);
		if (!target) {
			throw InternalError("MSVC template address lost its published target");
		}
		if (value.kind == CanonicalTypeKind::MemberObjectPointerValue) {
			const auto field = table_.recordMemberAt(target->declaring_class, unpackMemberObjectPointerValueOrdinal(value.array_extent));
			tryAppendTemplateNumber(field.offset_bytes);
			return;
		}
		// Embedded external names share the template-id's back-reference table.
		out() += "$1?";
		appendName(target->name.view());
		if (target->declaring_class) {
			appendName(tryGetSimpleAbiRecordName(table_, target->declaring_class));
		}
		for (NamespaceHandle ns = target->ns; !ns.isGlobal(); ns = gNamespaceRegistry.getParent(ns)) {
			appendName(gNamespaceRegistry.getName(ns));
		}
		out() += '@';
		if (target->function) {
			out() += target->declaring_class ? 'Q' : 'Y';
			scheduleFunction(pending, target->function, static_cast<bool>(target->declaring_class));
		} else {
			out() += '3';
			appendBuiltin(table_.node(unqualifiedTemplateObjectType(value.child)).builtin);
			appendCVQualifier(out(), target->object_cv);
		}
	}

	bool tryAppendTemplateNumber(std::optional<int64_t> number) {
		if (!number) {
			return false;
		}
		out() += "$0";
		appendMsvcNumber(out(), *number);
		return true;
	}

	// Integral and nullptr non-type values use MSVC's `$0` + number form; a parameter
	// declared `auto`/`decltype(auto)` prefixes the deduced type with `$M`.
	// Identities the ABI encodes as a symbol stay fail-closed until their target
	// is published.
	bool tryAppendTemplateValueArgument(const TemplateTypeArg& arg, const TemplateParameterNode* parameter) {
		FlashCpp::NonTypeValueIdentity identity = arg.valueIdentity();
		// A null pointer constant can be stamped as an Integral zero whose value type
		// is nullptr_t or a member pointer. A pointer-to-member parameter declared
		// through an alias can also flatten its value type to the pointee while
		// keeping the member-class owner. The ABI encoder keys its nullptr and typed
		// null-member-pointer paths off the identity kind, so normalize those forms
		// before encoding.
		if (identity.kind == FlashCpp::NonTypeValueIdentityKind::Integral && identity.value == 0) {
			const TypeCategory value_category = identity.value_type_index.category();
			const bool member_pointer_parameter = parameter != nullptr && parameter->has_type() &&
				(parameter->type_specifier_node().has_member_class() || parameter->type_specifier_node().has_member_class_entity() ||
					parameter->type_specifier_node().has_member_class_type_id());
			if (value_category == TypeCategory::Nullptr || value_category == TypeCategory::MemberObjectPointer ||
				value_category == TypeCategory::MemberFunctionPointer || member_pointer_parameter) {
				identity = FlashCpp::NonTypeValueIdentity::makeNullptr(identity.value_type_index);
			}
		}
		if (identity.is_dependent) {
			return false;
		}
		const bool null_member_pointer =
			identity.kind == FlashCpp::NonTypeValueIdentityKind::MemberPointer && identity.isNullMemberPointer();
		if (identity.kind != FlashCpp::NonTypeValueIdentityKind::Integral &&
			identity.kind != FlashCpp::NonTypeValueIdentityKind::Nullptr && !null_member_pointer) {
			return false;
		}
		if ((identity.kind == FlashCpp::NonTypeValueIdentityKind::Nullptr || null_member_pointer) && parameter != nullptr && parameter->has_type() &&
			!isPlaceholderAutoType(parameter->type_specifier_node().category())) {
			TypeSpecifierNode declared = normalizeTypeSpecifierForMangling(parameter->type_specifier_node());
			if (declared.category() == TypeCategory::MemberObjectPointer || declared.category() == TypeCategory::MemberFunctionPointer ||
				declared.has_member_class() || declared.has_member_class_entity() || declared.has_member_class_type_id()) {
				tryBindPublishedMemberClassEntity(declared);
				const auto type = tryImportEncodableSyntaxType(declared);
				if (!type) {
					return false;
				}
				const TypeId unqualified = table_.withoutTopLevelQualifiers(*type);
				const auto kind = table_.node(unqualified).kind;
				if (kind == CanonicalTypeKind::MemberObjectPointer || kind == CanonicalTypeKind::MemberFunctionPointer) {
					return tryAppendTemplateNumber(nullPointerNumber(unqualified));
				}
			}
		}
		bool auto_typed = false;
		if (parameter != nullptr && parameter->kind() == TemplateParameterKind::NonType && parameter->has_type()) {
			const TypeSpecifierNode& declared = parameter->type_specifier_node();
			if (declared.category() == TypeCategory::Auto || declared.category() == TypeCategory::DeclTypeAuto) {
				if ((identity.kind != FlashCpp::NonTypeValueIdentityKind::Integral || !isIntegralType(identity.value_type_index.category())) &&
					(identity.kind != FlashCpp::NonTypeValueIdentityKind::Nullptr || identity.value_type_index.category() != TypeCategory::Nullptr)) {
					return false;
				}
				out() += "$M";
				const TypeSpecifierNode deduced(identity.value_type_index, TypeQualifier::None, SizeInBits{0}, Token{}, CVQualifier::None);
				appendSyntaxType(deduced, MsvcTypeUse::TemplateArgument);
				auto_typed = true;
			}
		}
		switch (identity.kind) {
		case FlashCpp::NonTypeValueIdentityKind::Integral:
		case FlashCpp::NonTypeValueIdentityKind::Nullptr:
			out() += auto_typed ? "0" : "$0";
			appendMsvcNumber(out(), identity.value);
			return true;
		default:
			return false;
		}
	}

	bool tryAppendFunctionTemplateArgument(const TemplateTypeArg& arg, const TemplateParameterNode* parameter) {
		if (arg.is_template_template_arg || arg.is_dependent) {
			return false;
		}
		if (arg.is_value) {
			if (parameter != nullptr && parameter->kind() != TemplateParameterKind::NonType) {
				return false;
			}
			return tryAppendTemplateValueArgument(arg, parameter);
		}
		if (parameter != nullptr && parameter->kind() != TemplateParameterKind::Type) {
			return false;
		}
		auto syntax = makeTypeSpecifierFromTemplateArgInfo(toTemplateArgInfo(arg), Token{});
		if (!syntax) {
			return false;
		}
		const auto type = tryImportEncodableSyntaxType(*syntax);
		if (!type || table_.hasDependentTypeComponents(*type)) {
			return false;
		}
		encode(*type, MsvcTypeUse::TemplateArgument);
		return true;
	}

	// Only concrete, canonical arguments are encodable. Template-template and
	// dependent shapes still have no published function-template argument
	// identity here and are rejected instead of given a fallback spelling.
	bool tryAppendFunctionTemplateArguments(std::span<const TemplateTypeArg> args) {
		for (const TemplateTypeArg& arg : args) {
			if (!tryAppendFunctionTemplateArgument(arg, nullptr)) {
				return false;
			}
		}
		return true;
	}

	bool tryAppendFunctionTemplateArguments(std::span<const TemplateTypeArg> args,
		std::span<const TemplateParameterNode> parameters) {
		size_t pack_parameters = 0;
		for (const TemplateParameterNode& parameter : parameters) {
			if (parameter.is_variadic()) {
				++pack_parameters;
			}
		}
		if (pack_parameters > 1) {
			return false;
		}
		size_t arg_index = 0;
		for (size_t parameter_index = 0; parameter_index < parameters.size(); ++parameter_index) {
			const TemplateParameterNode& parameter = parameters[parameter_index];
			if (!parameter.is_variadic()) {
				if (arg_index >= args.size() || !tryAppendFunctionTemplateArgument(args[arg_index++], &parameter)) {
					return false;
				}
				continue;
			}
			const size_t trailing = parameters.size() - parameter_index - 1;
			if (args.size() < arg_index + trailing) {
				return false;
			}
			const size_t pack_count = args.size() - arg_index - trailing;
			if (pack_count == 0) {
				// MSVC spells an empty pack at its parameter position: type
				// packs as `$$V`, value packs as `$S`.
				if (parameter.kind() == TemplateParameterKind::Type) {
					out() += "$$V";
				} else if (parameter.kind() == TemplateParameterKind::NonType) {
					out() += "$S";
				} else {
					return false;
				}
				continue;
			}
			for (size_t i = 0; i < pack_count; ++i) {
				if (!tryAppendFunctionTemplateArgument(args[arg_index++], &parameter)) {
					return false;
				}
			}
		}
		return arg_index == args.size();
	}

	void appendLegacySyntaxType(const TypeSpecifierNode& syntax, MsvcTypeUse use) {
		if (use == MsvcTypeUse::Parameter) {
			appendParameterTypeCode(out(), syntax);
		} else {
			appendTypeCode(out(), syntax);
		}
	}

	void appendName(std::string_view name) {
		auto& names = references().names;
		const auto found = std::find(names.begin(), names.end(), name);
		if (found != names.end()) {
			out() += static_cast<char>('0' + (found - names.begin()));
			return;
		}
		if (names.size() < 10) {
			names.emplace_back(name);
		}
		out().append(name).append('@');
	}

	// A compiler-generated source name (the `?A0x` unnamed-namespace component)
	// is spelled out at every occurrence, as in the native COFF ABI. It never
	// enters the name back-reference table that ordinary identifiers use.
	void appendSpecialSourceName(std::string_view name) {
		out().append(name).append('@');
	}

	std::string_view requiredMsvcAnonymousNamespaceComponent(NamespaceHandle namespace_handle) {
		if (!hasAnonymousNamespaceComponent(namespace_handle)) {
			return {};
		}
		const std::string_view component = tryGetMsvcAnonymousNamespaceComponent(namespace_handle);
		if (component.empty()) {
			throw InternalError("MSVC name mangling: missing translation-unit anonymous-namespace component");
		}
		return component;
	}

	void appendNamespacePathFromHandle(NamespaceHandle namespace_handle, std::string_view anonymous_component) {
		const std::vector<std::string_view> namespace_path = buildNamespacePathFromHandle(namespace_handle);
		for (auto it = namespace_path.rbegin(); it != namespace_path.rend(); ++it) {
			if (it->empty()) {
				appendSpecialSourceName(anonymous_component);
			} else {
				appendName(*it);
			}
		}
	}

	void appendRecordNameComponents(const TypeInfo& info, NamespaceHandle type_namespace, std::string_view anonymous_component) {
		std::string_view qualified = getQualifiedTypeInfoName(info);
		const std::string_view namespace_prefix = gNamespaceRegistry.getQualifiedName(type_namespace);
		if (!namespace_prefix.empty() && qualified.starts_with(namespace_prefix)) {
			qualified = qualified.substr(namespace_prefix.size());
		}
		while (qualified.starts_with("::")) {
			qualified.remove_prefix(2);
		}
		appendQualifiedName(qualified);
		appendNamespacePathFromHandle(type_namespace, anonymous_component);
	}

	void appendQualifiedName(std::string_view name) {
		for (size_t separator = name.rfind("::"); separator != std::string_view::npos; separator = name.rfind("::")) {
			appendName(name.substr(separator + 2));
			name = name.substr(0, separator);
		}
		appendName(name);
	}

	const TypeInfo* findNominalType(TypeId type, CanonicalTypeKind kind) {
		switch (kind) {
		case CanonicalTypeKind::Record:
			return tryFindTypeInfoByEntityId(table_.recordEntity(type));
		case CanonicalTypeKind::NestedRecord:
			return tryFindTypeInfoByEntityId(table_.nestedRecordEntity(type));
		case CanonicalTypeKind::Enum:
			return tryFindTypeInfoByEntityId(table_.enumEntity(type));
		default:
			return nullptr;
		}
	}

	std::optional<TypeId> importSyntaxType(const TypeSpecifierNode& syntax) {
		const TypeInfo* const info = is_struct_type(syntax.category()) ? tryGetTypeInfo(syntax.type_index()) : nullptr;
		if (info == nullptr || !info->isTemplateInstantiation() || info->isDependentPlaceholder()) {
			return tryImportSupportedCanonicalWithClassFallback(table_, syntax, CanonicalTypeImportContext::Exact);
		}
		std::optional<TypeId> specialization = tryResolveAliasedMemberSpecialization(table_, syntax, *info);
		if (!specialization) {
			const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table_, *info);
			if (imported.status != CanonicalTypeImportStatus::Supported) {
				return std::nullopt;
			}
			specialization = table_.resolveAliasTemplateSpecializations(resolvePublishedCanonicalTarget(imported.type));
		}
		const auto shaped = importCanonicalShapedBase(table_, syntax, CanonicalTypeImportContext::Exact, *specialization);
		if (shaped.status != CanonicalTypeImportStatus::Supported) {
			return std::nullopt;
		}
		return shaped.type;
	}

	TypeId publishedNominalType(TypeId type) {
		type = resolvePublishedCanonicalOwner(table_, type);
		const auto found = plain_owner_types_.find(type);
		return found == plain_owner_types_.end() ? type : found->second;
	}

	bool canEncode(TypeId type) {
		std::vector<TypeId> pending{type};
		std::unordered_set<TypeId> visited;
		while (!pending.empty()) {
			const TypeId current = resolvePublishedCanonicalOwner(table_, pending.back());
			pending.pop_back();
			if (!visited.insert(current).second) {
				continue;
			}
			const CanonicalTypeNode node = table_.node(current);
			switch (node.kind) {
			case CanonicalTypeKind::Builtin:
				break;
			case CanonicalTypeKind::MemberObjectPointer:
			case CanonicalTypeKind::MemberFunctionPointer:
				pending.push_back(table_.memberPointerOwner(current));
				pending.push_back(node.child);
				break;
			case CanonicalTypeKind::Qualified:
			case CanonicalTypeKind::Pointer:
			case CanonicalTypeKind::LValueReference:
			case CanonicalTypeKind::RValueReference:
			case CanonicalTypeKind::Array:
				pending.push_back(node.child);
				break;
			case CanonicalTypeKind::Function:
				if (hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::DependentNoexceptFunction)) {
					return false;
				}
				pending.push_back(node.child);
				for (TypeId param = table_.functionParameters(current); param; param = table_.functionParameterNext(param)) {
					pending.push_back(table_.functionParameterType(param));
				}
				break;
			case CanonicalTypeKind::Record:
			case CanonicalTypeKind::NestedRecord:
			case CanonicalTypeKind::Enum: {
				const TypeInfo* const info = findNominalType(current, node.kind);
				if (info == nullptr || info->isTemplateInstantiation()) {
					return false;
				}
				if (node.kind == CanonicalTypeKind::NestedRecord) {
					pending.push_back(table_.nestedRecordOwner(current));
				}
				break;
			}
			case CanonicalTypeKind::TemplateSpecialization: {
				if (const auto plain_owner = tryResolvePlainOwnerMemberSpecialization(table_, current)) {
					plain_owner_types_.try_emplace(current, *plain_owner);
					pending.push_back(*plain_owner);
					break;
				}
				const TypeId owner = table_.templateSpecializationOwner(current);
				if (tryGetClassTemplateDeclarationName(table_.templateSpecializationDecl(current)).empty()) {
					return false;
				}
				if (owner) {
					pending.push_back(owner);
				} else if (!templateNamespace(current).isValid()) {
					return false;
				}
				for (TypeId arg = table_.templateSpecializationArguments(current); arg; arg = table_.templateArgumentNext(arg)) {
					const auto kind = table_.templateArgumentKind(arg);
					if (kind == CanonicalTemplateArgKind::Type) {
						pending.push_back(table_.templateArgumentType(arg));
					} else if (kind == CanonicalTemplateArgKind::Template) {
						if (!canEncodeTemplateTemplateArgument(arg)) {
							return false;
						}
					} else if (kind != CanonicalTemplateArgKind::Value || (!classTemplateArgumentNumber(arg) && !canEncodeTemplateAddress(arg))) {
						return false;
					}
				}
				break;
			}
			default:
				return false;
			}
		}
		return true;
	}

	void appendBuiltin(CanonicalBuiltinKind builtin) {
		if (builtin == CanonicalBuiltinKind::SignedChar) {
			out() += 'C';
		} else if (builtin == CanonicalBuiltinKind::Nullptr) {
			out() += "$$T";
		} else if (!tryAppendMsvcBuiltinTypeCode(out(), canonicalBuiltinToTypeCategory(builtin).value())) {
			throw InternalError("MSVC name mangling: unsupported canonical builtin type");
		}
	}

	void appendRecordTag(TypeId type, const TypeInfo* info) {
		const StructTypeInfo* const record = info == nullptr ? nullptr : info->getStructInfo();
		if (record != nullptr) {
			out() += record->is_union ? 'T' : (record->default_access == AccessSpecifier::Private ? 'V' : 'U');
			return;
		}
		if (table_.node(type).kind == CanonicalTypeKind::TemplateSpecialization) {
			const auto pattern = requireFrontendContext().templateDecls().primaryClassTemplatePattern(table_.templateSpecializationDecl(type));
			if (pattern && pattern->is<TemplateClassDeclarationNode>()) {
				const auto& decl = pattern->as<TemplateClassDeclarationNode>().class_decl_node();
				out() += decl.is_union() ? 'T' : (decl.is_class() ? 'V' : 'U');
				return;
			}
		}
		out() += 'U';
	}

	NamespaceHandle templateNamespace(TypeId type) {
		const auto owner = requireFrontendContext().templateDecls().primaryClassTemplateOwner(table_.templateSpecializationDecl(type));
		return owner ? namespaceHandleFromOwnerId(*owner) : NamespaceHandle{};
	}

	void appendNominal(std::vector<Work>& pending, TypeId type, bool include_tag) {
		type = publishedNominalType(type);
		const auto kind = table_.node(type).kind;
		if (include_tag) {
			if (kind == CanonicalTypeKind::Enum) {
				out() += "W4";
			} else {
				appendRecordTag(type, findNominalType(type, kind));
			}
		}
		pending.push_back({{}, Action::NameComponent, MsvcTypeUse::Type});
		pending.push_back({type, Action::NameComponent, MsvcTypeUse::Type});
	}

	void appendNameComponent(std::vector<Work>& pending, TypeId type) {
		if (!type) {
			out() += '@';
			return;
		}
		type = publishedNominalType(type);
		const auto kind = table_.node(type).kind;
		if (kind != CanonicalTypeKind::TemplateSpecialization) {
			const TypeInfo& info = *findNominalType(type, kind);
			if (kind == CanonicalTypeKind::NestedRecord) {
				const auto name = info.name().view();
				const size_t separator = name.rfind("::");
				appendName(name.substr(separator == std::string_view::npos ? 0 : separator + 2));
				pending.push_back({table_.nestedRecordOwner(type), Action::NameComponent, MsvcTypeUse::Type});
			} else {
				NamespaceHandle type_namespace;
				if (append_anonymous_namespace_type_components_) {
					type_namespace = info.namespaceHandle();
					if (!hasAnonymousNamespaceComponent(type_namespace) && hasAnonymousNamespaceComponent(info.sourceNamespace())) {
						type_namespace = info.sourceNamespace();
					}
				}
				if (append_anonymous_namespace_type_components_ && hasAnonymousNamespaceComponent(type_namespace)) {
					appendRecordNameComponents(info, type_namespace, requiredMsvcAnonymousNamespaceComponent(type_namespace));
				} else {
					appendQualifiedName(getQualifiedTypeInfoName(info));
				}
			}
			return;
		}
		if (const TypeId owner = table_.templateSpecializationOwner(type)) {
			pending.push_back({owner, Action::NameComponent, MsvcTypeUse::Type});
		} else {
			pending.push_back({type, Action::TemplateNamespace, MsvcTypeUse::Type});
		}
		if (const auto found = template_components_.find(type); found != template_components_.end()) {
			appendName(found->second);
			return;
		}
		// Template-ids have a fresh back-reference context. Their completed unqualified
		// component is then eligible for a name back-reference in the enclosing scope.
		pending.push_back({type, Action::TemplateEnd, MsvcTypeUse::Type});
		template_scopes_.emplace_back();
		out() += "?$";
		appendName(tryGetClassTemplateDeclarationName(table_.templateSpecializationDecl(type)));
		if (const TypeId args = table_.templateSpecializationArguments(type)) {
			pending.push_back({args, Action::TemplateArguments, MsvcTypeUse::TemplateArgument});
		}
	}

	void scheduleFunction(std::vector<Work>& pending, TypeId type, bool member) {
		const CanonicalTypeNode node = table_.node(type);
		if (member) {
			ReferenceQualifier ref = ReferenceQualifier::None;
			if (hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::FunctionLValueRef)) {
				ref = ReferenceQualifier::LValueReference;
			} else if (hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::FunctionRValueRef)) {
				ref = ReferenceQualifier::RValueReference;
			}
			appendMsvcThisQualifierCode(out(), ref, node.qualifiers);
		}
		appendMsvcCallingConventionCode(out(), static_cast<CallingConvention>(node.builtin));
		pending.push_back({type, Action::FunctionEnd, MsvcTypeUse::Type});
		if (const TypeId params = table_.functionParameters(type)) {
			pending.push_back({params, Action::Parameters, MsvcTypeUse::Parameter});
		}
		pending.push_back({node.child, Action::Type, MsvcTypeUse::Result});
	}

	void appendType(std::vector<Work>& pending, TypeId type, MsvcTypeUse use) {
		CanonicalTypeNode node = table_.node(type);
		CVQualifier cv = CVQualifier::None;
		if (node.kind == CanonicalTypeKind::Qualified) {
			cv = node.qualifiers;
			type = node.child;
			node = table_.node(type);
		}
		const bool is_tag = isCanonicalClassTypeKind(node.kind) || node.kind == CanonicalTypeKind::Enum;
		const bool is_pointer = node.kind == CanonicalTypeKind::Pointer || node.kind == CanonicalTypeKind::MemberObjectPointer ||
			node.kind == CanonicalTypeKind::MemberFunctionPointer;
		if (node.kind == CanonicalTypeKind::Function) {
			if (use == MsvcTypeUse::Parameter) {
				out() += 'P';
			} else if (use != MsvcTypeUse::Pointee) {
				out() += "$$A";
			}
			out() += '6';
			scheduleFunction(pending, type, false);
			return;
		}
		if (use == MsvcTypeUse::Pointee) {
			appendCVQualifier(out(), node.kind == CanonicalTypeKind::Array ? CVQualifier::None : cv);
		} else if (use == MsvcTypeUse::Result && (is_tag || (!is_pointer && cv != CVQualifier::None && node.builtin != CanonicalBuiltinKind::Void))) {
			out() += '?';
			appendCVQualifier(out(), cv);
		} else if (use == MsvcTypeUse::TemplateArgument && !is_pointer && cv != CVQualifier::None) {
			out() += "$$C";
			appendCVQualifier(out(), cv);
		}
		if (is_pointer) {
			out() += static_cast<char>('P' + static_cast<uint8_t>(cv));
		}
		switch (node.kind) {
		case CanonicalTypeKind::Builtin:
			appendBuiltin(node.builtin);
			break;
		case CanonicalTypeKind::Pointer:
		case CanonicalTypeKind::LValueReference:
		case CanonicalTypeKind::RValueReference:
			if (node.kind == CanonicalTypeKind::LValueReference) {
				out() += 'A';
			} else if (node.kind == CanonicalTypeKind::RValueReference) {
				out() += "$$Q";
			}
			if (table_.node(node.child).kind != CanonicalTypeKind::Function) {
				out() += 'E';
			}
			pending.push_back({node.child, Action::Type, MsvcTypeUse::Pointee});
			break;
		case CanonicalTypeKind::MemberObjectPointer: {
			const CanonicalTypeNode member = table_.node(node.child);
			const CVQualifier member_cv = member.kind == CanonicalTypeKind::Qualified ? member.qualifiers : CVQualifier::None;
			out().append('E').append(static_cast<char>('Q' + static_cast<uint8_t>(member_cv)));
			pending.push_back({node.child, Action::Type, MsvcTypeUse::Type});
			appendNominal(pending, table_.memberPointerOwner(type), false);
			break;
		}
		case CanonicalTypeKind::MemberFunctionPointer:
			out() += '8';
			pending.push_back({node.child, Action::MemberFunction, MsvcTypeUse::Type});
			appendNominal(pending, table_.memberPointerOwner(type), false);
			break;
		case CanonicalTypeKind::Array:
			appendArray(pending, type, use);
			break;
		case CanonicalTypeKind::Record:
		case CanonicalTypeKind::NestedRecord:
		case CanonicalTypeKind::Enum:
		case CanonicalTypeKind::TemplateSpecialization:
			appendNominal(pending, type, true);
			break;
		default:
			throw InternalError("MSVC name mangling: unsupported canonical type");
		}
	}

	void appendArray(std::vector<Work>& pending, TypeId type, MsvcTypeUse use) {
		if (use == MsvcTypeUse::Parameter) {
			out() += "QE";
			pending.push_back({table_.node(type).child, Action::Type, MsvcTypeUse::Pointee});
			return;
		}
		if (use == MsvcTypeUse::Result || use == MsvcTypeUse::TemplateArgument) {
			out() += "$$B";
		}
		TypeId element = type;
		uint64_t rank = 0;
		for (CanonicalTypeNode node = table_.node(element); node.kind == CanonicalTypeKind::Array; node = table_.node(element)) {
			++rank;
			element = node.child;
		}
		out() += 'Y';
		appendMsvcUnsignedNumber(out(), rank);
		for (TypeId dimension = type; dimension != element; dimension = table_.node(dimension).child) {
			appendMsvcUnsignedNumber(out(), table_.node(dimension).array_extent);
		}
		pending.push_back({element, Action::Type, MsvcTypeUse::TemplateArgument});
	}

	void encode(TypeId type, MsvcTypeUse use) {
		std::vector<Work> pending{{type, Action::Type, use}};
		emitWorklist(pending);
	}

	void emitWorklist(std::vector<Work>& pending) {
		while (!pending.empty()) {
			const Work work = pending.back();
			pending.pop_back();
			switch (work.action) {
			case Action::Type:
				if (work.use == MsvcTypeUse::Parameter) {
					const auto& parameters = references().parameters;
					const auto found = std::find(parameters.begin(), parameters.end(), work.type);
					if (found != parameters.end()) {
						out() += static_cast<char>('0' + (found - parameters.begin()));
						break;
					}
					pending.push_back({work.type, Action::RememberParameter, work.use, out().preview().size()});
				}
				appendType(pending, work.type, work.use);
				break;
			case Action::Parameters:
				if (const TypeId next = table_.functionParameterNext(work.type)) {
					pending.push_back({next, Action::Parameters, work.use});
				}
				pending.push_back({table_.functionParameterType(work.type), Action::Type, work.use});
				break;
			case Action::RememberParameter: {
				auto& parameters = references().parameters;
				if (parameters.size() < 10 && out().preview().size() - work.output_start > 1) {
					parameters.push_back(work.type);
				}
				break;
			}
			case Action::MemberFunction:
				scheduleFunction(pending, work.type, true);
				break;
			case Action::TemplateArguments:
				if (const TypeId next = table_.templateArgumentNext(work.type)) {
					pending.push_back({next, Action::TemplateArguments, work.use});
				}
				switch (table_.templateArgumentKind(work.type)) {
				case CanonicalTemplateArgKind::Type:
					pending.push_back({table_.templateArgumentType(work.type), Action::Type, work.use});
					break;
				case CanonicalTemplateArgKind::Template:
					if (!tryAppendTemplateTemplateArgument(work.type)) {
						throw InternalError("MSVC name mangling: unsupported canonical template template argument");
					}
					break;
				default:
					if (!tryAppendTemplateNumber(classTemplateArgumentNumber(work.type))) {
						appendTemplateAddress(pending, work.type);
					}
					break;
				}
				break;
			case Action::NameComponent:
				appendNameComponent(pending, work.type);
				break;
			case Action::TemplateEnd: {
				const auto component = template_components_.try_emplace(work.type, out().preview()).first;
				out().reset();
				template_scopes_.pop_back();
				appendName(component->second);
				break;
			}
			case Action::TemplateNamespace: {
				const NamespaceHandle ns = templateNamespace(work.type);
				if (append_anonymous_namespace_type_components_ && hasAnonymousNamespaceComponent(ns)) {
					appendNamespacePathFromHandle(ns, requiredMsvcAnonymousNamespaceComponent(ns));
				} else {
					const auto namespaces = buildNamespacePathFromHandle(ns);
					for (auto it = namespaces.rbegin(); it != namespaces.rend(); ++it) {
						appendName(*it);
					}
				}
				break;
			}
			case Action::FunctionEnd: {
				const auto flags = table_.node(work.type).flags;
				appendFunctionEnd(!table_.functionParameters(work.type), hasCanonicalTypeNodeFlag(flags, CanonicalTypeNodeFlags::VariadicFunction),
					hasCanonicalTypeNodeFlag(flags, CanonicalTypeNodeFlags::NoexceptFunction));
				break;
			}
			}
		}
	}

	StringBuilder& output_;
	CanonicalTypeTable& table_;
	BackReferences symbol_references_;
	std::deque<TemplateScope> template_scopes_;
	std::unordered_map<TypeId, std::string> template_components_;
	// Repairs belong to one syntax import; a rolled-back TypeId can be reused.
	std::unordered_map<TypeId, TypeId> plain_owner_types_;
	bool use_canonical_signature_;
	bool append_anonymous_namespace_type_components_ = false;
};

// Resolve a data symbol's owning canonical class from published declaration and
// TypeInfo identity. Alias targets, member-owned specializations, and
// unmaterialized namespace-owned owners are composed from identity only; shapes
// without a published owner return nullopt and keep the compatibility name.
inline std::optional<TypeId> tryImportCanonicalDataOwner(CanonicalTypeTable& table, const TypeInfo& owner) {
	if (!owner.isTemplateInstantiation() || owner.isDependentPlaceholder()) {
		if (const TypeSpecifierNode* alias_syntax = owner.aliasTypeSpecifier();
			alias_syntax != nullptr) {
			CanonicalTypeTransaction transaction(table);
			const std::optional<TypeId> aliased = tryResolveAliasedMemberSpecialization(table, *alias_syntax, owner);
			if (aliased.has_value() && isCanonicalClassTypeKind(table.node(*aliased).kind)) {
				transaction.commit();
				return aliased;
			}
		}
		CanonicalTypeTransaction transaction(table);
		const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, owner);
		if (imported.status != CanonicalTypeImportStatus::Supported) {
			return std::nullopt;
		}
		const TypeId resolved = resolvePublishedCanonicalTarget(imported.type);
		if (!isCanonicalClassTypeKind(table.node(resolved).kind)) {
			return std::nullopt;
		}
		transaction.commit();
		return resolved;
	}
	if (const TypeSpecifierNode* alias_syntax = owner.aliasTypeSpecifier();
		alias_syntax != nullptr) {
		if (const std::optional<TypeId> aliased = tryResolveAliasedMemberSpecialization(table, *alias_syntax, owner)) {
			return aliased;
		}
	}
	{
		CanonicalTypeTransaction transaction(table);
		const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, owner);
		if (imported.status == CanonicalTypeImportStatus::Supported) {
			const TypeId surface = resolvePublishedCanonicalTarget(imported.type);
			TypeId specialization = table.resolveAliasTemplateSpecializations(surface);
			if (const std::optional<TypeId> plain_owner = tryResolvePlainOwnerMemberSpecialization(table, surface)) {
				specialization = *plain_owner;
			}
			if (specialization && isCanonicalClassTypeKind(table.node(specialization).kind)) {
				transaction.commit();
				return specialization;
			}
		}
	}
	const std::optional<TypeId> shallow = tryImportShallowSpecializationIdentity(table, owner);
	if (shallow.has_value() && table.node(*shallow).kind == CanonicalTypeKind::TemplateSpecialization) {
		const TemplateDeclId primary = table.templateSpecializationDecl(*shallow);
		const std::optional<OwnerId> primary_owner = requireFrontendContext().templateDecls().primaryClassTemplateOwner(primary);
		if (primary_owner.has_value() && namespaceHandleFromOwnerId(*primary_owner).isValid()) {
			return shallow;
		}
	}
	return std::nullopt;
}

inline const TypeInfo* tryFindTypeInfoForStructInfo(const StructTypeInfo& struct_info) {
	if (struct_info.own_type_index_.has_value()) {
		if (const TypeInfo* info = tryGetTypeInfo(*struct_info.own_type_index_)) {
			return info;
		}
	}
	if (struct_info.declaration_node != nullptr && struct_info.declaration_node->has_entity_id()) {
		if (const TypeInfo* info = tryFindTypeInfoByEntityId(struct_info.declaration_node->entity_id())) {
			return info;
		}
	}
	const TypeInfo* found = nullptr;
	for (size_t slot = 1; slot < getTypeInfoCount(); ++slot) {
		const TypeInfo* info = tryGetTypeInfo(TypeIndex{slot});
		if (info != nullptr && info->getStructInfo() == &struct_info) {
			if (found != nullptr && found != info) {
				return nullptr;
			}
			found = info;
		}
	}
	return found;
}

inline const TypeInfo* tryFindTypeInfoForDataOwnerId(OwnerId owner) {
	if (!owner) {
		return nullptr;
	}
	if (isClassOwnedOwnerId(owner)) {
		return tryFindTypeInfoByEntityId(classEntityFromOwnerId(owner));
	}
	if (!isTemplateOwnedOwnerId(owner)) {
		return nullptr;
	}
	const TemplateDeclId primary = templateDeclFromOwnerId(owner);
	const TypeInfo* matched = nullptr;
	for (size_t slot = 1; slot < getTypeInfoCount(); ++slot) {
		const TypeInfo* info = tryGetTypeInfo(TypeIndex{slot});
		if (info == nullptr) {
			continue;
		}
		bool matches = info->publishedClassTemplatePrimary() == primary;
		if (!matches) {
			const StructTypeInfo* struct_info = info->getStructInfo();
			if (struct_info != nullptr && struct_info->declaration_node != nullptr) {
				const StructDeclarationNode* pattern = struct_info->declaration_node->injected_class_pattern_declaration();
				matches = pattern != nullptr && pattern->has_template_decl_id() && pattern->template_decl_id() == primary;
			}
		}
		if (!matches) {
			continue;
		}
		if (matched != nullptr && matched != info) {
			return nullptr;
		}
		matched = info;
	}
	return matched;
}

inline NamespaceHandle tryGetDeclarationNamespaceHandle(const DeclarationNode& declaration) {
	if (!declaration.has_lexical_scope_id()) {
		return NamespaceHandle{};
	}
	const ScopeMetadataView metadata = readScopeMetadata(gSymbolTable, declaration.lexical_scope_id());
	if (metadata.scope_type == ScopeType::Global) {
		return NamespaceRegistry::GLOBAL_NAMESPACE;
	}
	if (metadata.scope_type == ScopeType::Namespace) {
		return metadata.namespace_handle;
	}
	return NamespaceHandle{};
}

// A variable-template instantiation reaches lowering after its enclosing scope
// was left, so its declaration node may no longer carry a namespace scope. The
// primary's published owner is the stable namespace identity for both mangling
// and storage binding.
inline NamespaceHandle tryGetVariableTemplateNamespaceHandle(TemplateDeclId primary) {
	if (!primary) {
		return NamespaceHandle{};
	}
	const std::optional<OwnerId> owner = requireFrontendContext().templateDecls().primaryVariableTemplateOwner(primary);
	return owner.has_value() ? namespaceHandleFromOwnerId(*owner) : NamespaceHandle{};
}

inline bool isTranslationUnitLocalCanonicalOwner(CanonicalTypeTable& table, TypeId owner) {
	for (size_t depth = 0; owner && depth < 128; ++depth) {
		const CanonicalTypeKind kind = table.node(owner).kind;
		if (kind == CanonicalTypeKind::TemplateSpecialization) {
			const TypeId owner_link = table.templateSpecializationOwner(owner);
			if (!owner_link) {
				return hasAnonymousNamespaceComponent(tryGetCanonicalTemplatePrimaryComponents(table.templateSpecializationDecl(owner)).ns);
			}
			owner = resolvePublishedCanonicalOwner(table, owner_link);
			continue;
		}
		if (kind == CanonicalTypeKind::NestedRecord) {
			owner = resolvePublishedCanonicalOwner(table, table.nestedRecordOwner(owner));
			continue;
		}
		break;
	}
	const TypeInfo* info = tryFindPublishedCanonicalClassTypeInfo(table, owner);
	return info != nullptr && isTranslationUnitLocalClassOwner(*info);
}

inline bool isTranslationUnitLocalVariableTemplateOwner(const VariableDeclarationNode& variable) {
	if (!variable.has_variable_template_identity()) {
		return false;
	}
	const TemplateDeclId primary = variable.variable_template_primary();
	const TypeId specialization = variable.variable_template_specialization();
	if (primary && specialization) {
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		const TypeId owner = table.templateSpecializationOwner(specialization);
		if (owner && isTranslationUnitLocalCanonicalOwner(table, owner)) {
			return true;
		}
	}
	if (!primary) {
		return false;
	}
	const std::optional<OwnerId> owner = requireFrontendContext().templateDecls().primaryVariableTemplateOwner(primary);
	if (owner.has_value() && isClassOwnedOwnerId(*owner)) {
		const TypeInfo* info = tryFindTypeInfoByEntityId(classEntityFromOwnerId(*owner));
		return info != nullptr && isTranslationUnitLocalClassOwner(*info);
	}
	return false;
}

inline std::optional<TypeId> tryImportCanonicalDataObjectType(CanonicalTypeTable& table, TypeId published_type, const TypeSpecifierNode* syntax) {
	if (published_type) {
		if (table.hasDependentTypeComponents(published_type)) {
			return std::nullopt;
		}
		return published_type;
	}
	if (syntax == nullptr) {
		return std::nullopt;
	}
	CanonicalTypeTransaction transaction(table);
	TypeSpecifierNode bound = *syntax;
	tryBindPublishedTypeEntity(bound);
	const CanonicalTypeImport imported = importCanonicalType(table, bound);
	if (imported.status != CanonicalTypeImportStatus::Supported || table.hasDependentTypeComponents(imported.type)) {
		return std::nullopt;
	}
	transaction.commit();
	return imported.type;
}

inline MangledName tryGenerateCanonicalItaniumDataMemberSymbolName(CanonicalTypeTable& table, TypeId owner_type, StringHandle member_name,
	TypeId member_template_arguments) {
	const std::string_view name = member_name.isValid() ? member_name.view() : std::string_view{};
	if (!isOrdinaryAbiFunctionName(name)) {
		return {};
	}
	try {
		std::vector<TypeId> chain;
		if (!tryBuildCanonicalItaniumOwnerChain(table, owner_type, chain)) {
			return {};
		}
		itaniumAnonymousNamespaceComponentSignal() = false;
		StringBuilder builder;
		ItaniumManglingCtx context(builder);
		context += "_Z";
		appendCanonicalItaniumNameChainWithSuffix<ItaniumManglingCtx, true>(context, table, canonicalItaniumRootNamespace(table, chain.front()), chain, {}, true,
			[&](ItaniumManglingCtx& out, std::string& prefix) {
				out += static_cast<uint64_t>(name.size());
				out += name;
				if (member_template_arguments) {
					StringBuilder key_builder;
					key_builder.append(prefix).append(static_cast<uint64_t>(name.size())).append(name);
					prefix = std::string(key_builder.commit());
					out.addSubstitution(prefix);
					appendCanonicalItaniumTemplateArgs<ItaniumManglingCtx, true>(out, table, member_template_arguments);
				}
			});
		return commitItaniumFunctionMangledName(builder, context);
	} catch (const InternalError&) {
		return {};
	}
}

inline MangledName tryGenerateCanonicalItaniumNamespaceDataSymbolName(CanonicalTypeTable& table, NamespaceHandle namespace_handle, StringHandle name_handle,
	TypeId template_arguments) {
	const std::string_view name = name_handle.isValid() ? name_handle.view() : std::string_view{};
	if (!namespace_handle.isValid() || !isOrdinaryAbiFunctionName(name)) {
		return {};
	}
	try {
		itaniumAnonymousNamespaceComponentSignal() = false;
		StringBuilder builder;
		ItaniumManglingCtx context(builder);
		if (namespace_handle.isGlobal() && !template_arguments) {
			builder.append(name);
			return MangledName(builder.commit());
		}
		context += "_Z";
		if (namespace_handle.isGlobal()) {
			context += static_cast<uint64_t>(name.size());
			context += name;
			if (template_arguments) {
				StringBuilder key_builder;
				key_builder.append(static_cast<uint64_t>(name.size())).append(name);
				context.addSubstitution(std::string(key_builder.commit()));
				appendCanonicalItaniumTemplateArgs<ItaniumManglingCtx, true>(context, table, template_arguments);
			}
			return commitItaniumFunctionMangledName(builder, context);
		}
		appendCanonicalItaniumNameChainWithSuffix<ItaniumManglingCtx, true>(context, table, namespace_handle, std::span<const TypeId>{}, {}, true,
			[&](ItaniumManglingCtx& out, std::string& prefix) {
				out += static_cast<uint64_t>(name.size());
				out += name;
				if (template_arguments) {
					StringBuilder key_builder;
					key_builder.append(prefix).append(static_cast<uint64_t>(name.size())).append(name);
					prefix = std::string(key_builder.commit());
					out.addSubstitution(prefix);
					appendCanonicalItaniumTemplateArgs<ItaniumManglingCtx, true>(out, table, template_arguments);
				}
			});
		return commitItaniumFunctionMangledName(builder, context);
	} catch (const InternalError&) {
		return {};
	}
}

inline std::string_view tryGetPublishedVariableTemplatePrimaryName(TemplateDeclId primary) {
	const std::optional<ASTNode> pattern = requireFrontendContext().templateDecls().primaryVariablePattern(primary);
	if (!pattern.has_value() || !pattern->is<TemplateVariableDeclarationNode>()) {
		return {};
	}
	const VariableDeclarationNode& variable = pattern->as<TemplateVariableDeclarationNode>().variable_decl_node();
	const std::string_view name = variable.declaration().identifier_token().value();
	if (!isOrdinaryAbiFunctionName(name)) {
		return {};
	}
	return name;
}

inline bool isEncodableItaniumVariableTemplateSpecialization(CanonicalTypeTable& table, TypeId specialization) {
	if (table.node(specialization).kind != CanonicalTypeKind::TemplateSpecialization) {
		return false;
	}
	for (TypeId arg = table.templateSpecializationArguments(specialization); arg; arg = table.templateArgumentNext(arg)) {
		const auto kind = table.templateArgumentKind(arg);
		if (kind == CanonicalTemplateArgKind::Type) {
			if (!isItaniumEncodableCanonicalType(table, table.templateArgumentType(arg))) {
				return false;
			}
			continue;
		}
		if (kind == CanonicalTemplateArgKind::Template) {
			if (!canEncodeItaniumTemplateTemplateArgumentOwner(table, arg) ||
				!tryGetPublishedTemplateTemplateArgumentName(table.templateArgumentTemplate(arg),
					table.templateArgumentTemplateOwner(arg)).has_value()) {
				return false;
			}
			continue;
		}
		if (kind != CanonicalTemplateArgKind::Value ||
			!isEncodableItaniumClassTemplateValue(table, table.templateArgumentValue(arg))) {
			return false;
		}
	}
	return true;
}

inline MangledName tryGenerateCanonicalItaniumVariableTemplateSymbolName(CanonicalTypeTable& table, TemplateDeclId primary, TypeId specialization) {
	if (!primary || !specialization || table.node(specialization).kind != CanonicalTypeKind::TemplateSpecialization ||
		table.templateSpecializationDecl(specialization) != primary) {
		return {};
	}
	const std::string_view name = tryGetPublishedVariableTemplatePrimaryName(primary);
	if (name.empty() || !isEncodableItaniumVariableTemplateSpecialization(table, specialization)) {
		return {};
	}
	try {
		const TypeId owner = table.templateSpecializationOwner(specialization);
		if (owner) {
			std::vector<TypeId> chain;
			if (!tryBuildCanonicalItaniumOwnerChain(table, owner, chain)) {
				return {};
			}
			itaniumAnonymousNamespaceComponentSignal() = false;
			StringBuilder builder;
			ItaniumManglingCtx context(builder);
			context += "_Z";
			appendCanonicalItaniumNameChainWithSuffix<ItaniumManglingCtx, true>(context, table, canonicalItaniumRootNamespace(table, chain.front()), chain, {}, true,
				[&](ItaniumManglingCtx& out, std::string& prefix) {
					out += static_cast<uint64_t>(name.size());
					out += name;
					StringBuilder key_builder;
					key_builder.append(prefix).append(static_cast<uint64_t>(name.size())).append(name);
					prefix = std::string(key_builder.commit());
					out.addSubstitution(prefix);
					appendCanonicalItaniumTemplateArgs<ItaniumManglingCtx, true>(out, table, specialization);
				});
			return commitItaniumFunctionMangledName(builder, context);
		}
		const std::optional<OwnerId> primary_owner = requireFrontendContext().templateDecls().primaryVariableTemplateOwner(primary);
		if (!primary_owner.has_value() || !namespaceHandleFromOwnerId(*primary_owner).isValid()) {
			return {};
		}
		return tryGenerateCanonicalItaniumNamespaceDataSymbolName(table, namespaceHandleFromOwnerId(*primary_owner),
			StringTable::getOrInternStringHandle(name), specialization);
	} catch (const InternalError&) {
		return {};
	}
}

inline MsvcDataSymbolKind msvcDataSymbolKindForAccess(AccessSpecifier access) {
	switch (access) {
	case AccessSpecifier::Private:
		return MsvcDataSymbolKind::PrivateStatic;
	case AccessSpecifier::Protected:
		return MsvcDataSymbolKind::ProtectedStatic;
	case AccessSpecifier::Public:
		return MsvcDataSymbolKind::PublicStatic;
	}
	return MsvcDataSymbolKind::PublicStatic;
}

inline MangledName tryGenerateCanonicalMsvcDataMemberSymbolName(CanonicalTypeTable& table, const TypeInfo& owner, StringHandle member_name,
	AccessSpecifier access, TypeId published_type, const TypeSpecifierNode* type_syntax) {
	const std::string_view name = member_name.isValid() ? member_name.view() : std::string_view{};
	if (!isOrdinaryAbiFunctionName(name)) {
		return {};
	}
	const std::optional<TypeId> owner_type = tryImportCanonicalDataOwner(table, owner);
	if (!owner_type.has_value()) {
		return {};
	}
	const std::optional<TypeId> data_type = tryImportCanonicalDataObjectType(table, published_type, type_syntax);
	if (!data_type.has_value()) {
		return {};
	}
	StringBuilder builder;
	MsvcManglingCtx context(builder, table, true);
	if (!context.tryAppendDataSymbol(name, {}, *owner_type, {}, msvcDataSymbolKindForAccess(access), *data_type)) {
		builder.reset();
		return {};
	}
	return MangledName(builder.commit());
}

inline MangledName tryGenerateCanonicalMsvcVariableTemplateSymbolName(CanonicalTypeTable& table, TemplateDeclId primary, TypeId specialization,
	AccessSpecifier access, TypeId published_type, const TypeSpecifierNode* type_syntax) {
	if (!primary || !specialization || table.node(specialization).kind != CanonicalTypeKind::TemplateSpecialization ||
		table.templateSpecializationDecl(specialization) != primary) {
		return {};
	}
	const std::string_view name = tryGetPublishedVariableTemplatePrimaryName(primary);
	if (name.empty()) {
		return {};
	}
	const std::optional<TypeId> data_type = tryImportCanonicalDataObjectType(table, published_type, type_syntax);
	if (!data_type.has_value()) {
		return {};
	}
	const TypeId owner = table.templateSpecializationOwner(specialization);
	MsvcDataSymbolKind storage_kind = MsvcDataSymbolKind::Global;
	NamespaceHandle namespace_handle{};
	if (owner) {
		storage_kind = msvcDataSymbolKindForAccess(access);
	} else {
		namespace_handle = tryGetVariableTemplateNamespaceHandle(primary);
		if (!namespace_handle.isValid()) {
			return {};
		}
	}
	StringBuilder builder;
	MsvcManglingCtx context(builder, table, true);
	if (!context.tryAppendDataSymbol(name, specialization, owner, namespace_handle, storage_kind, *data_type)) {
		builder.reset();
		return {};
	}
	return MangledName(builder.commit());
}

inline MangledName tryGenerateCanonicalMsvcNamespaceDataSymbolName(CanonicalTypeTable& table, NamespaceHandle namespace_handle, StringHandle name_handle,
	const TypeSpecifierNode* type_syntax) {
	const std::string_view name = name_handle.isValid() ? name_handle.view() : std::string_view{};
	if (!namespace_handle.isValid() || !isOrdinaryAbiFunctionName(name)) {
		return {};
	}
	const std::optional<TypeId> data_type = tryImportCanonicalDataObjectType(table, {}, type_syntax);
	if (!data_type.has_value()) {
		return {};
	}
	StringBuilder builder;
	MsvcManglingCtx context(builder, table, true);
	if (context.tryAppendDataSymbol(name, {}, {}, namespace_handle, MsvcDataSymbolKind::Global, *data_type)) {
		return MangledName(builder.commit());
	}
	builder.reset();
	return {};
}

// Public data-symbol entry points. Every migrated shape encodes only from the
// published owner, declaration name, canonical type, and canonical template
// arguments; an unpublishable shape returns an empty name so the caller keeps
// the compatibility spelling.
inline MangledName tryGenerateCanonicalDataMemberSymbolName(const TypeInfo& owner, StringHandle member_name, AccessSpecifier access,
	TypeId published_type, const TypeSpecifierNode* type_syntax) {
	FlashCpp::ManglingTelemetryScope telemetry_scope;
	try {
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		if (g_mangling_style == ManglingStyle::Itanium) {
			const std::optional<TypeId> owner_type = tryImportCanonicalDataOwner(table, owner);
			if (!owner_type.has_value()) {
				return {};
			}
			return tryGenerateCanonicalItaniumDataMemberSymbolName(table, *owner_type, member_name, {});
		}
		return tryGenerateCanonicalMsvcDataMemberSymbolName(table, owner, member_name, access, published_type, type_syntax);
	} catch (const InternalError&) {
		return {};
	}
}

inline const TypeSpecifierNode* tryGetStaticMemberDeclaredTypeSyntax(const StructStaticMember& member) {
	if (!member.declaration.has_value()) {
		return nullptr;
	}
	if (const DeclarationNode* declaration = member.declaration->get_if<DeclarationNode>()) {
		return &declaration->type_specifier_node();
	}
	if (const VariableDeclarationNode* variable = member.declaration->get_if<VariableDeclarationNode>()) {
		return &variable->declaration().type_specifier_node();
	}
	return nullptr;
}

inline MangledName tryGenerateCanonicalDataMemberSymbolName(const TypeInfo& owner, const StructStaticMember& member, const TypeSpecifierNode* type_syntax) {
	return tryGenerateCanonicalDataMemberSymbolName(owner, member.getName(), member.access, member.canonical_type_id, type_syntax);
}

inline MangledName tryGenerateCanonicalDataMemberSymbolName(const StructTypeInfo& owner_struct, const StructStaticMember& member) {
	const TypeInfo* owner = tryFindTypeInfoForStructInfo(owner_struct);
	if (owner == nullptr) {
		return {};
	}
	return tryGenerateCanonicalDataMemberSymbolName(*owner, member, tryGetStaticMemberDeclaredTypeSyntax(member));
}

inline MangledName tryGenerateCanonicalVariableTemplateDataSymbolName(const VariableDeclarationNode& variable, const TypeSpecifierNode& type_syntax) {
	FlashCpp::ManglingTelemetryScope telemetry_scope;
	if (!variable.has_variable_template_identity()) {
		return {};
	}
	try {
		const TemplateDeclId primary = variable.variable_template_primary();
		const TypeId specialization = variable.variable_template_specialization();
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		if (g_mangling_style == ManglingStyle::Itanium) {
			return tryGenerateCanonicalItaniumVariableTemplateSymbolName(table, primary, specialization);
		}
		return tryGenerateCanonicalMsvcVariableTemplateSymbolName(table, primary, specialization, variable.access(),
			variable.variable_template_declared_type(), &type_syntax);
	} catch (const InternalError&) {
		return {};
	}
}

inline MangledName tryGenerateCanonicalNamespaceDataSymbolName(const DeclarationNode& declaration, const TypeSpecifierNode& type_syntax) {
	FlashCpp::ManglingTelemetryScope telemetry_scope;
	try {
		const NamespaceHandle namespace_handle = tryGetDeclarationNamespaceHandle(declaration);
		if (!namespace_handle.isValid()) {
			return {};
		}
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		if (g_mangling_style == ManglingStyle::Itanium) {
			return tryGenerateCanonicalItaniumNamespaceDataSymbolName(table, namespace_handle, declaration.identifier_token().handle(), {});
		}
		return tryGenerateCanonicalMsvcNamespaceDataSymbolName(table, namespace_handle, declaration.identifier_token().handle(), &type_syntax);
	} catch (const InternalError&) {
		return {};
	}
}

// Encode only the parameter list of a function, for comparing overloads by the
// MSVC callable identity that conversion ranking already uses.
inline std::string_view msvcFunctionParameterListIdentity(const FunctionDeclarationNode& function) {
	StringBuilder builder;
	try {
		MsvcManglingCtx context(builder, requireFrontendContext().canonicalTypes(), true);
		for (const ASTNode& parameter : function.parameter_nodes()) {
			if (!parameter.is<DeclarationNode>()) {
				builder.reset();
				return {};
			}
			context.appendSyntaxType(parameter.as<DeclarationNode>().type_specifier_node(), MsvcTypeUse::Parameter);
		}
		context.appendFunctionEnd(function.parameter_nodes().empty(), function.is_variadic(), false);
		return builder.commit();
	} catch (const CompileError&) {
		builder.reset();
		return {};
	} catch (const InternalError&) {
		builder.reset();
		return {};
	}
}

// Generate MSVC mangled name for a function
// Uses StringBuilder for efficient string construction and returns a committed string_view
// Parameters:
//   func_name: The unmangled function name
//   return_type: Return type for the function
//   param_types: Vector of parameter types
//   is_variadic: True if function has ... ellipsis parameter
//   struct_name: Class/struct name for member functions (empty for free functions)
//   namespace_path: Namespace components for namespace-scoped functions
// Returns: MangledName containing the committed string_view
inline MangledName generateMangledName(std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, bool is_variadic, StringHandle struct_name, std::span<const std::string_view> namespace_path,
	Linkage linkage, bool is_const_method, ReferenceQualifier function_ref_qualifier, bool is_static_member, ConstructorVariant constructor_variant);

inline MangledName generateMangledName(std::string_view func_name, const TypeSpecifierNode& return_type, std::span<const ASTNode> param_nodes,
	bool is_variadic, StringHandle struct_name, std::span<const std::string_view> namespace_path, Linkage linkage, bool is_const_method,
	ReferenceQualifier function_ref_qualifier, bool is_static_member, ConstructorVariant constructor_variant);

inline MangledName generateMangledName(std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, bool is_variadic, StringHandle struct_name, std::span<const std::string_view> namespace_path,
	Linkage linkage, bool is_const_method) {
	return generateMangledName(func_name, return_type, param_types, is_variadic, struct_name, namespace_path, linkage, is_const_method,
		ReferenceQualifier::None, false, ConstructorVariant::Complete);
}

inline MangledName generateMangledName(std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, bool is_variadic, StringHandle struct_name, std::span<const std::string_view> namespace_path,
	Linkage linkage, bool is_const_method, ReferenceQualifier function_ref_qualifier, bool is_static_member, ConstructorVariant constructor_variant) {
	FlashCpp::ManglingTelemetryScope telemetry_scope;
	StringBuilder builder;
	std::string_view struct_name_sv = StringTable::getStringView(struct_name);

	// Special case: main function is never mangled
	if (func_name == "main" && !struct_name.isValid() && namespace_path.empty()) {
		builder.append("main");
		return MangledName(builder.commit());
	}

	// extern "C" linkage: no mangling, use the function name as-is
	if (linkage == Linkage::C) {
		builder.append(func_name);
		return MangledName(builder.commit());
	}

	// Check mangling style and use appropriate mangler
	if (g_mangling_style == ManglingStyle::Itanium) {
		// Use Itanium C++ ABI name mangling with substitution tracking.
		// Pre-populate the substitution table with the class-context prefixes so that
		// parameter types matching the enclosing class use S_/S0_/... back-references.
		ItaniumManglingCtx ctx(builder);
		ctx.setNamespacePath(namespace_path);
		if (struct_name.isValid() && tryAppendCanonicalItaniumMemberFunctionName(ctx, struct_name, namespace_path, func_name, param_types,
				is_variadic, is_const_method, function_ref_qualifier, constructor_variant)) {
			return commitItaniumFunctionMangledName(builder, ctx);
		}
		ItaniumLegacyOwnerName legacy_owner = struct_name.isValid() && namespace_path.empty()
			? resolveItaniumMemberOwnerName(struct_name, namespace_path)
			: ItaniumLegacyOwnerName{struct_name, {}};
		std::span<const std::string_view> legacy_path = namespace_path;
		if (!legacy_owner.namespace_path.empty()) {
			legacy_path = legacy_owner.namespace_path;
		}
		ctx.setNamespacePath(legacy_path);
		if (legacy_owner.owner.isValid() || !legacy_path.empty()) {
			populateSubstitutionsFromClassContext(ctx, legacy_owner.owner, legacy_path);
		}
		generateItaniumMangledName(ctx, func_name, return_type, param_types, is_variadic, legacy_owner.owner, legacy_path,
			is_const_method, function_ref_qualifier, constructor_variant);
		return commitItaniumFunctionMangledName(builder, ctx);
	}

	// Match the compatibility symbols used by callers of template-owned members.
	MsvcManglingCtx context(builder, requireFrontendContext().canonicalTypes(), !isTemplateInstantiationOwner(struct_name, namespace_path));
	context.appendFunctionHead(func_name, struct_name_sv, namespace_path, is_const_method, function_ref_qualifier, is_static_member);
	context.appendSyntaxType(return_type, MsvcTypeUse::Result);
	for (const TypeSpecifierNode& param_type : param_types) {
		context.appendSyntaxType(param_type, MsvcTypeUse::Parameter);
	}
	context.appendFunctionEnd(param_types.empty(), is_variadic, false);

	return MangledName(builder.commit());
}

inline MangledName generateMangledName(std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, bool is_variadic, StringHandle struct_name, std::span<const std::string_view> namespace_path,
	Linkage linkage, bool is_const_method, bool is_static_member, ConstructorVariant constructor_variant) {
	return generateMangledName(func_name, return_type, param_types, is_variadic, struct_name, namespace_path, linkage, is_const_method,
		ReferenceQualifier::None, is_static_member, constructor_variant);
}

// Overload that accepts parameter nodes directly to avoid creating a temporary vector
inline MangledName generateMangledName(
	std::string_view func_name,
	const TypeSpecifierNode& return_type,
	std::span<const ASTNode> param_nodes,
	bool is_variadic,
	StringHandle struct_name,
	std::span<const std::string_view> namespace_path,
	Linkage linkage,
	bool is_const_method) {
	return generateMangledName(func_name, return_type, param_nodes, is_variadic, struct_name, namespace_path, linkage, is_const_method,
		ReferenceQualifier::None, false, ConstructorVariant::Complete);
}

inline MangledName generateMangledName(std::string_view func_name, const TypeSpecifierNode& return_type, std::span<const ASTNode> param_nodes,
	bool is_variadic, StringHandle struct_name, std::span<const std::string_view> namespace_path, Linkage linkage, bool is_const_method,
	ReferenceQualifier function_ref_qualifier, bool is_static_member, ConstructorVariant constructor_variant) {
	FlashCpp::ManglingTelemetryScope telemetry_scope;
	StringBuilder builder;
	std::string_view struct_name_sv = StringTable::getStringView(struct_name);

	// Special case: main function is never mangled
	if (func_name == "main" && !struct_name.isValid() && namespace_path.empty()) {
		builder.append("main");
		return MangledName(builder.commit());
	}

	// extern "C" linkage: no mangling, use the function name as-is
	if (linkage == Linkage::C) {
		builder.append(func_name);
		return MangledName(builder.commit());
	}

	// Check mangling style and use appropriate mangler
	if (g_mangling_style == ManglingStyle::Itanium) {
		// Use Itanium C++ ABI name mangling with substitution tracking.
		ItaniumManglingCtx ctx(builder);
		ctx.setNamespacePath(namespace_path);
		if (struct_name.isValid()) {
			std::vector<TypeSpecifierNode> canonical_param_types;
			canonical_param_types.reserve(param_nodes.size());
			for (const ASTNode& parameter : param_nodes) {
				canonical_param_types.push_back(parameter.as<DeclarationNode>().type_specifier_node());
			}
			if (tryAppendCanonicalItaniumMemberFunctionName(ctx, struct_name, namespace_path, func_name, canonical_param_types,
					is_variadic, is_const_method, function_ref_qualifier, constructor_variant)) {
				return commitItaniumFunctionMangledName(builder, ctx);
			}
		}
		ItaniumLegacyOwnerName legacy_owner = struct_name.isValid() && namespace_path.empty()
			? resolveItaniumMemberOwnerName(struct_name, namespace_path)
			: ItaniumLegacyOwnerName{struct_name, {}};
		std::span<const std::string_view> legacy_path = namespace_path;
		if (!legacy_owner.namespace_path.empty()) {
			legacy_path = legacy_owner.namespace_path;
		}
		ctx.setNamespacePath(legacy_path);
		if (legacy_owner.owner.isValid() || !legacy_path.empty()) {
			populateSubstitutionsFromClassContext(ctx, legacy_owner.owner, legacy_path);
		}
		generateItaniumMangledName(ctx, func_name, return_type, param_nodes, is_variadic, legacy_owner.owner, legacy_path,
			is_const_method, function_ref_qualifier, constructor_variant);
		return commitItaniumFunctionMangledName(builder, ctx);
	}

	// Match the compatibility symbols used by callers of template-owned members.
	MsvcManglingCtx context(builder, requireFrontendContext().canonicalTypes(), !isTemplateInstantiationOwner(struct_name, namespace_path));
	context.appendFunctionHead(func_name, struct_name_sv, namespace_path, is_const_method, function_ref_qualifier, is_static_member);
	context.appendSyntaxType(return_type, MsvcTypeUse::Result);
	for (const ASTNode& param : param_nodes) {
		context.appendSyntaxType(param.as<DeclarationNode>().type_specifier_node(), MsvcTypeUse::Parameter);
	}
	context.appendFunctionEnd(param_nodes.empty(), is_variadic, false);

	return MangledName(builder.commit());
}

inline MangledName generateMangledName(std::string_view func_name, const TypeSpecifierNode& return_type, std::span<const ASTNode> param_nodes,
	bool is_variadic, StringHandle struct_name, std::span<const std::string_view> namespace_path, Linkage linkage, bool is_const_method,
	bool is_static_member, ConstructorVariant constructor_variant) {
	return generateMangledName(func_name, return_type, param_nodes, is_variadic, struct_name, namespace_path, linkage, is_const_method,
		ReferenceQualifier::None, is_static_member, constructor_variant);
}

// Generate mangled name with non-type template arguments
// Used for template specializations like get<0>, get<1>
inline MangledName generateMangledNameWithTemplateArgs(std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, std::span<const int64_t> non_type_template_args, bool is_variadic, StringHandle struct_name,
	std::span<const std::string_view> namespace_path, bool is_const_method, ReferenceQualifier function_ref_qualifier) {
	if (func_name == "main" && !struct_name.isValid() && namespace_path.empty()) {
		StringBuilder builder;
		builder.append("main");
		return MangledName(builder.commit());
	}

	// Use Itanium ABI for template specializations (most portable)
	if (g_mangling_style == ManglingStyle::Itanium) {
		StringBuilder builder;
		itaniumAnonymousNamespaceComponentSignal() = false;
		generateItaniumMangledNameWithTemplateArgs(builder, func_name, return_type, param_types,
												   non_type_template_args, is_variadic, struct_name, namespace_path, is_const_method, function_ref_qualifier);
		return commitItaniumPlainFunctionMangledName(builder);
	}

	// MSVC: Append template args to function name (simplified)
	// Format: ?func_name<0>@...
	StringBuilder name_with_args;
	name_with_args.append(func_name);
	if (!non_type_template_args.empty()) {
		name_with_args.append("<");
		for (size_t i = 0; i < non_type_template_args.size(); ++i) {
			if (i > 0)
				name_with_args.append(",");
			name_with_args.append(static_cast<uint64_t>(non_type_template_args[i]));
		}
		name_with_args.append(">");
	}

	// Fall back to regular mangling with modified name
	return generateMangledName(name_with_args.commit(), return_type, param_types, is_variadic, struct_name, namespace_path, Linkage::CPlusPlus,
		is_const_method, function_ref_qualifier, false, ConstructorVariant::Complete);
}

inline MangledName generateMangledNameWithTemplateArgs(std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, std::span<const int64_t> non_type_template_args, bool is_variadic, StringHandle struct_name,
	std::span<const std::string_view> namespace_path, bool is_const_method) {
	return generateMangledNameWithTemplateArgs(func_name, return_type, param_types, non_type_template_args, is_variadic, struct_name, namespace_path,
		is_const_method, ReferenceQualifier::None);
}

// Overload accepting NamespaceHandle so callers can pass declaration-site namespace metadata
// directly without rebuilding a namespace component vector.
inline MangledName generateMangledNameWithTemplateArgs(std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, std::span<const int64_t> non_type_template_args, bool is_variadic, StringHandle struct_name,
	NamespaceHandle namespace_handle, bool is_const_method, ReferenceQualifier function_ref_qualifier) {
	return generateMangledNameWithTemplateArgs(func_name, return_type, param_types, non_type_template_args, is_variadic, struct_name,
		buildNamespacePathFromHandle(namespace_handle), is_const_method, function_ref_qualifier);
}

inline MangledName generateMangledNameWithTemplateArgs(std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, std::span<const int64_t> non_type_template_args, bool is_variadic, StringHandle struct_name,
	NamespaceHandle namespace_handle, bool is_const_method) {
	return generateMangledNameWithTemplateArgs(func_name, return_type, param_types, non_type_template_args, is_variadic, struct_name, namespace_handle,
		is_const_method, ReferenceQualifier::None);
}

// MSVC function-template ids come from the published primary declaration and
// canonical argument types. The owner is a declaration OwnerId derived from a
// namespace handle or a class entity, never from a re-spelled name. Shapes
// without a published primary or with non-type, pack, or dependent arguments
// are rejected rather than routed to a compatibility hash spelling.
inline MangledName generateMsvcFunctionTemplateMangledName(std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, std::span<const TemplateTypeArg> type_template_args, bool is_variadic,
	StringHandle struct_name, NamespaceHandle namespace_handle, bool is_const_method, ReferenceQualifier function_ref_qualifier) {
	const std::vector<std::string_view> namespace_path = buildNamespacePathFromHandle(namespace_handle);
	const TypeInfo* const owner_info = tryGetFunctionTemplateOwnerInfo(struct_name);
	std::optional<OwnerId> owner;
	if (struct_name.isValid()) {
		if (owner_info == nullptr) {
			throw CompileError(std::string("MSVC function-template mangling: unresolved owner '") + std::string(StringTable::getStringView(struct_name)) + "'");
		}
		owner = tryGetFunctionTemplateOwnerId(*owner_info);
	} else {
		owner = ownerIdFromNamespaceHandle(namespace_handle.isValid() ? namespace_handle : NamespaceRegistry::GLOBAL_NAMESPACE);
	}
	if (!owner) {
		throw CompileError(std::string("MSVC function-template mangling: no published owner for '") + std::string(func_name) + "'");
	}
	auto& declarations = requireFrontendContext().templateDecls();
	const auto primary = declarations.findPrimaryFunctionTemplateByOwnerAndName(*owner, StringTable::getOrInternStringHandle(func_name));
	if (!primary) {
		throw CompileError(std::string("MSVC function-template mangling: no published primary for '") + std::string(func_name) + "'");
	}
	const auto primary_name = declarations.primaryFunctionTemplateName(*primary);
	const auto published_owner = declarations.primaryFunctionTemplateOwner(*primary);
	if (!primary_name || !published_owner || published_owner->value != owner->value) {
		throw InternalError("MSVC function-template mangling: inconsistent published declaration identity");
	}
	StringBuilder builder;
	MsvcManglingCtx context(builder, requireFrontendContext().canonicalTypes(), !isTemplateInstantiationOwner(struct_name, namespace_path));
	const bool is_static = owner_info != nullptr && publishedFunctionTemplateIsStatic(*primary, StringTable::getOrInternStringHandle(func_name));
	if (!context.tryAppendFunctionTemplateHead(*primary_name, type_template_args, owner_info, namespace_path, is_const_method, function_ref_qualifier,
		is_static)) {
		throw CompileError("MSVC function-template mangling: unsupported canonical type argument");
	}
	context.appendSyntaxType(return_type, MsvcTypeUse::Result);
	for (const TypeSpecifierNode& param_type : param_types) {
		context.appendSyntaxType(param_type, MsvcTypeUse::Parameter);
	}
	context.appendFunctionEnd(param_types.empty(), is_variadic, false);
	return MangledName(builder.commit());
}

inline const StructMemberFunction* findPublishedMemberTemplate(const TypeInfo* owner, TemplateDeclId primary_id, OverloadableOperator requested_operator) {
	const StructTypeInfo* layout = owner != nullptr ? owner->getStructInfo() : nullptr;
	if (layout == nullptr) {
		return nullptr;
	}
	const auto find_member = [&](OverloadableOperator kind) {
		return std::ranges::find_if(layout->member_functions, [primary_id, kind](const StructMemberFunction& candidate) {
			const auto* declaration = candidate.function_decl.get_if<TemplateFunctionDeclarationNode>();
			return declaration != nullptr && declaration->template_decl_id() == primary_id && candidate.operator_kind == kind;
		});
	};
	auto found = find_member(requested_operator);
	if (found == layout->member_functions.end() && requested_operator != OverloadableOperator::None) {
		found = find_member(OverloadableOperator::None);
	}
	return found == layout->member_functions.end() ? nullptr : &*found;
}

// The instantiator supplies the selected primary and the materialized signature.
inline MangledName tryGenerateMsvcFunctionTemplateInstantiationName(const TemplateFunctionDeclarationNode& primary,
	const FunctionDeclarationNode& function, std::span<const TemplateTypeArg> args) {
	if (!primary.has_template_decl_id() || primary.function_decl_node().is_hidden_friend() || function.linkage() == Linkage::C) {
		return {};
	}
	const std::span<const TemplateParameterNode> parameters = primary.template_parameters();
	size_t pack_index = parameters.size();
	for (size_t i = 0; i < parameters.size(); ++i) {
		if (!parameters[i].is_variadic()) {
			continue;
		}
		// Assigning concrete arguments across more than one pack is ambiguous;
		// keep the legacy spelling for those shapes.
		if (pack_index != parameters.size()) {
			return {};
		}
		pack_index = i;
	}
	const auto matches_parameter = [](const TemplateParameterNode& parameter, const TemplateTypeArg& arg) {
		if (arg.is_template_template_arg) {
			return false;
		}
		if (parameter.kind() == TemplateParameterKind::Type) {
			return !arg.is_value;
		}
		if (parameter.kind() == TemplateParameterKind::NonType) {
			return arg.is_value;
		}
		return false;
	};
	const size_t fixed_count = parameters.size() - (pack_index < parameters.size() ? 1 : 0);
	if (args.size() < fixed_count) {
		return {};
	}
	if (pack_index == parameters.size() && args.size() != fixed_count) {
		return {};
	}
	for (size_t i = 0; i < pack_index; ++i) {
		if (!matches_parameter(parameters[i], args[i])) {
			return {};
		}
	}
	if (pack_index < parameters.size()) {
		const size_t pack_count = args.size() - fixed_count;
		for (size_t i = 0; i < pack_count; ++i) {
			if (!matches_parameter(parameters[pack_index], args[pack_index + i])) {
				return {};
			}
		}
	}
	for (size_t i = pack_index + 1; i < parameters.size(); ++i) {
		if (!matches_parameter(parameters[i], args[args.size() - (parameters.size() - i)])) {
			return {};
		}
	}

	FrontendContext& frontend = requireFrontendContext();
	const TemplateDeclId primary_id = primary.template_decl_id();
	const auto owner = frontend.templateDecls().primaryFunctionTemplateOwner(primary_id);
	const auto name = frontend.templateDecls().primaryFunctionTemplateName(primary_id);
	if (!owner || !name) {
		throw InternalError("MSVC function-template instantiation has no published primary identity");
	}
	// Member-template patterns can be built with the ordinary function parser.
	// The published primary owns the class identity before materialization.
	const bool use_member_encoder = isClassOrTemplateOwnedOwnerId(*owner);
	const NamespaceHandle ns = namespaceHandleFromOwnerId(*owner);
	const TypeInfo* owner_info = nullptr;
	const StructMemberFunction* member = nullptr;
	if (use_member_encoder) {
		if (!function.is_member_function() && !function.is_static()) {
			return {};
		}
		owner_info = tryGetTypeInfo(function.access_owner_type_index());
		member = findPublishedMemberTemplate(owner_info, primary_id, overloadableOperatorFromFunctionName(name->view()));
		if (member == nullptr) {
			return {};
		}
	} else if (!ns.isValid() || primary.function_decl_node().is_member_function() || function.is_member_function()) {
		return {};
	}
	StringBuilder builder;
	MsvcManglingCtx context(builder, frontend.canonicalTypes(), true);
	if (use_member_encoder) {
		if (!context.tryAppendCanonicalMemberFunctionTemplateHead(*name, args, parameters, *owner_info, *member, function)) {
			builder.reset();
			return {};
		}
	} else {
		const auto namespace_path = buildNamespacePathFromHandle(ns);
		if (!context.tryAppendFunctionTemplateHeadWithParameters(*name, args, parameters, nullptr, namespace_path, false,
			ReferenceQualifier::None, false)) {
			return {};
		}
	}
	context.appendSyntaxType(function.decl_node().type_specifier_node(), MsvcTypeUse::Result);
	for (const ASTNode& parameter : function.parameter_nodes()) {
		context.appendSyntaxType(parameter.as<DeclarationNode>().type_specifier_node(), MsvcTypeUse::Parameter);
	}
	context.appendFunctionEnd(function.parameter_nodes().empty(), function.is_variadic(), false);
	return MangledName(builder.commit());
}

// One template parameter's slice of the flattened instantiation argument list.
// A non-pack parameter owns exactly one argument; a parameter pack owns the
// arguments that remain after the fixed arity is accounted for.
struct ItaniumFreeTemplateArgumentGroup {
	size_t first_argument = 0;
	size_t argument_count = 0;
};

// Validate the flattened argument list against the parameter list and locate the
// single pack boundary. Each parameter's slice is derived on demand, so the
// mangling path allocates no group vector.
inline bool resolveItaniumFreeTemplateArgumentLayout(std::span<const TemplateParameterNode> parameters, std::span<const TemplateTypeArg> args,
	size_t& pack_index, size_t& fixed_count) {
	pack_index = parameters.size();
	for (size_t i = 0; i < parameters.size(); ++i) {
		if (!parameters[i].is_variadic()) {
			continue;
		}
		// Assigning concrete arguments across more than one pack is ambiguous.
		if (pack_index != parameters.size()) {
			return false;
		}
		pack_index = i;
	}
	fixed_count = parameters.size() - (pack_index < parameters.size() ? 1 : 0);
	return args.size() >= fixed_count && (pack_index < parameters.size() || args.size() == fixed_count);
}

inline ItaniumFreeTemplateArgumentGroup itaniumFreeTemplateArgumentGroup(size_t parameter_index,
	std::span<const TemplateParameterNode> parameters, std::span<const TemplateTypeArg> args, size_t pack_index, size_t fixed_count) {
	ItaniumFreeTemplateArgumentGroup group;
	if (parameter_index < pack_index) {
		group.first_argument = parameter_index;
		group.argument_count = 1;
	} else if (parameter_index == pack_index) {
		group.first_argument = pack_index;
		group.argument_count = args.size() - fixed_count;
	} else {
		group.first_argument = args.size() - (parameters.size() - parameter_index);
		group.argument_count = 1;
	}
	return group;
}

inline bool doesItaniumFreeTemplateArgumentMatchParameter(const TemplateParameterNode& parameter, const TemplateTypeArg& argument) {
	if (parameter.kind() == TemplateParameterKind::Type) {
		return !argument.is_template_template_arg && argument.isTypeArgument();
	}
	if (parameter.kind() == TemplateParameterKind::NonType) {
		return !argument.is_template_template_arg && argument.is_value;
	}
	if (parameter.kind() == TemplateParameterKind::Template) {
		return argument.is_template_template_arg && !argument.is_dependent && argument.template_decl_id;
	}
	return false;
}

inline std::string itaniumTemplateParameterKeyForIndex(uint32_t index) {
	char code[sizeof("T4294967295_") - 1];
	char* end = code;
	*end++ = 'T';
	if (index != 0) {
		end = std::to_chars(end, code + sizeof(code) - 1, index - 1).ptr;
	}
	*end++ = '_';
	return std::string(code, static_cast<size_t>(end - code));
}

inline std::optional<std::string> itaniumTemplateParameterReferenceKey(const TypeSpecifierNode& type, TemplateDeclId primary_id, size_t parameter_count) {
	const auto index = tryGetUnqualifiedCanonicalTemplateParameterIndex(type, primary_id);
	if (!index || *index >= parameter_count) {
		return std::nullopt;
	}
	return itaniumTemplateParameterKeyForIndex(*index);
}

// A flat `int (*)[3]` type-id keeps only pointer depth plus array dimensions and
// no pointee-array flag, so it is indistinguishable from `int* [3]`. Encoding
// either order would publish an ABI name for the other type; the shape stays on
// the legacy symbol until the abstract-declarator projection records the
// pointee array (see docs/KNOWN_ISSUES.md).
inline bool isAmbiguousItaniumArrayPointerSyntax(const TypeSpecifierNode& syntax) {
	return syntax.is_array() && syntax.runtime_pointer_depth() > 0 && !syntax.has_ordered_declarator();
}

// A dependent non-type parameter declaration spells its type parameter as a
// bare placeholder TypeIndex: `T V`, `T* P`, `const T* P` and `T** P` all carry
// the base TypeIndex of `T` and keep the pointer/cv wrapper on the specifier.
// Recover the ordinal from the published type-parameter names; a specifier that
// already publishes its own identity carries the ordinal directly.
inline std::optional<uint32_t> tryGetItaniumNonTypeParameterTypeIndex(const TypeSpecifierNode& type,
	std::span<const TemplateParameterNode> parameters) {
	if (type.has_template_parameter_decl()) {
		return type.template_parameter_index();
	}
	if (!type.type_index().is_valid()) {
		return std::nullopt;
	}
	const TypeInfo* type_info = tryGetTypeInfo(type.type_index());
	if (type_info == nullptr) {
		return std::nullopt;
	}
	const StringHandle name = type_info->name();
	for (size_t i = 0; i < parameters.size(); ++i) {
		if (parameters[i].kind() == TemplateParameterKind::Type && parameters[i].nameHandle() == name) {
			return static_cast<uint32_t>(i);
		}
	}
	return std::nullopt;
}

// Resolve that ordinal canonically. Pointer, reference, array and cv wrappers
// stay wrappers around the substituted argument: the imported base must be
// exactly a template-parameter node, so `T*` is never mistaken for a bare `T V`
// parameter that would emit `TnT_` plus a nullptr_t literal.
inline std::optional<uint32_t> tryResolveItaniumTemplateParameterIndexForType(CanonicalTypeTable& table, TypeSpecifierNode type,
	TemplateDeclId primary_id, std::span<const TemplateParameterNode> parameters) {
	if (type.has_template_parameter_decl() && type.template_decl_id() != primary_id) {
		return std::nullopt;
	}
	const std::optional<uint32_t> index = tryGetItaniumNonTypeParameterTypeIndex(type, parameters);
	if (!index.has_value()) {
		return std::nullopt;
	}
	type.set_template_parameter_decl(primary_id, *index);
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImport imported = importCanonicalTypeImpl(table, type, CanonicalTypeImportContext::Exact);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	TypeId base = imported.type;
	for (;;) {
		const CanonicalTypeNode node = table.node(base);
		if (node.kind == CanonicalTypeKind::TemplateParameter) {
			break;
		}
		switch (node.kind) {
		case CanonicalTypeKind::Qualified:
		case CanonicalTypeKind::Pointer:
		case CanonicalTypeKind::LValueReference:
		case CanonicalTypeKind::RValueReference:
		case CanonicalTypeKind::Array:
			base = node.child;
			continue;
		default:
			return std::nullopt;
		}
	}
	const uint32_t ordinal = unpackTemplateParameterIndex(table.node(base).array_extent);
	transaction.commit();
	return ordinal;
}

inline bool tryAppendItaniumTemplateParameterReference(ItaniumManglingCtx& output, const TypeSpecifierNode& type, TemplateDeclId primary_id,
	size_t parameter_count) {
	const std::optional<std::string> key = itaniumTemplateParameterReferenceKey(type, primary_id, parameter_count);
	if (!key) {
		return false;
	}
	if (!output.tryEmitSubstitution(*key)) {
		output += *key;
		output.addSubstitution(*key);
	}
	return true;
}

// Recover a published nominal identity from a bare TypeIndex. The shared
// nominal-component helper covers classes; enum parameters carry their
// declaration entity on the TypeInfo and are recovered here.
inline CanonicalTypeImport importItaniumNominalType(CanonicalTypeTable& table, const TypeSpecifierNode& syntax) {
	const CanonicalTypeImport imported = importCanonicalNominalComponent(table, syntax, CanonicalTypeImportContext::Exact);
	if (imported.status != CanonicalTypeImportStatus::UnmigratedNominal || !syntax.type_index().is_valid()) {
		return imported;
	}
	const TypeInfo* type_info = tryGetTypeInfo(syntax.type_index());
	if (type_info == nullptr || type_info->typeEnum() != TypeCategory::Enum) {
		return imported;
	}
	const EnumTypeInfo* enum_info = type_info->getEnumInfo();
	if (enum_info == nullptr || enum_info->declaration_node == nullptr || !enum_info->declaration_node->has_entity_id()) {
		return imported;
	}
	TypeSpecifierNode recovered = syntax;
	recovered.set_type_entity(enum_info->declaration_node->entity_id());
	return importCanonicalTypeImpl(table, recovered, CanonicalTypeImportContext::Exact);
}

// The flattened instantiation arguments and the parameter list they bind to.
// A non-type literal may be declared on an earlier type parameter (`T V`,
// `T* P`), so resolving its literal type needs the concrete type argument.
struct ItaniumFreeTemplateArgumentView {
	std::span<const TemplateParameterNode> parameters;
	std::span<const TemplateTypeArg> arguments;
	size_t pack_index;
	size_t fixed_count;
};

// The concrete type argument bound to type parameter `parameter_index`.
inline std::optional<TypeId> tryResolveItaniumTypeParameterArgumentType(CanonicalTypeTable& table, uint32_t parameter_index,
	const ItaniumFreeTemplateArgumentView& view) {
	const ItaniumFreeTemplateArgumentGroup group =
		itaniumFreeTemplateArgumentGroup(parameter_index, view.parameters, view.arguments, view.pack_index, view.fixed_count);
	if (group.argument_count != 1 || group.first_argument >= view.arguments.size()) {
		return std::nullopt;
	}
	const TemplateTypeArg& argument = view.arguments[group.first_argument];
	if (!argument.isTypeArgument() || argument.is_pack || argument.is_dependent || argument.dependent_name.isValid()) {
		return std::nullopt;
	}
	TypeSpecifierNode syntax = makeTypeSpecifierFromTemplateTypeArg(argument, Token{});
	const CanonicalTypeImport imported = importItaniumNominalType(table, syntax);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	return imported.type;
}

// [temp.param]/6 ignores the top-level cv of a non-type parameter's declared
// type, while every pointee, wrapper and member cv stays part of the type.
// Canonical import keeps them all, so strip only the outermost qualifier node:
// rebuilding the declarator from the flat syntax instead moves an inner pointer
// const onto the base for multi-level pointers (`int* const*` would become
// `const int**`). The caller owns any surrounding transaction.
inline std::optional<TypeId> tryImportItaniumTypeWithoutTopLevelCv(CanonicalTypeTable& table, const TypeSpecifierNode& syntax) {
	const CanonicalTypeImport imported = importItaniumNominalType(table, syntax);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	return table.withoutTopLevelQualifiers(imported.type);
}

// The same strip for a declared type shaped around a substituted base (`T* const*`
// with `T = int` imports as pointer-to-const-pointer-to-int).
inline std::optional<TypeId> tryImportItaniumShapedTypeWithoutTopLevelCv(CanonicalTypeTable& table, const TypeSpecifierNode& syntax, TypeId base) {
	const CanonicalTypeImport imported = importCanonicalShapedBase(table, syntax, CanonicalTypeImportContext::Exact, base);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	return table.withoutTopLevelQualifiers(imported.type);
}

// A dependent non-type parameter is preceded by its <template-param-decl> so
// the symbol distinguishes e.g. `auto V` from a concrete `int V`; see
// itanium-cxx-abi issue 47. `auto`/`decltype(auto)` have builtin placeholder
// codes, and a declaration built on a type parameter encodes that declared type
// symbolically (`T`, `T*`, `const T*`, `T**`).
inline bool tryAppendItaniumTemplateParameterDeclType(ItaniumManglingCtx& output, CanonicalTypeTable& table,
	const TypeSpecifierNode& declared_type, TemplateDeclId primary_id, std::span<const TemplateParameterNode> parameters) {
	const TypeSpecifierNode* encoded = &declared_type;
	TypeSpecifierNode stamped;
	if (!declared_type.has_template_parameter_decl()) {
		if (const std::optional<uint32_t> index = tryGetItaniumNonTypeParameterTypeIndex(declared_type, parameters); index.has_value()) {
			// A placeholder TypeIndex publishes no identity of its own; stamp the
			// recovered ordinal so the canonical importer can shape the declared
			// pointer/cv wrapper around the template parameter.
			stamped = declared_type;
			stamped.set_template_parameter_decl(primary_id, *index);
			encoded = &stamped;
		} else if (declared_type.category() == TypeCategory::Auto) {
			output += "Da";
			return true;
		} else if (declared_type.category() == TypeCategory::DeclTypeAuto) {
			output += "Dc";
			return true;
		} else if (declared_type.has_dependent_name_type()) {
			return false;
		}
	} else if (declared_type.template_decl_id() != primary_id) {
		return false;
	}
	const std::optional<TypeId> encoded_type = tryImportItaniumTypeWithoutTopLevelCv(table, *encoded);
	if (!encoded_type.has_value() || !isItaniumEncodableCanonicalType(table, *encoded_type)) {
		return false;
	}
	appendCanonicalItaniumTypeCodeWithSubstitution(output, table, *encoded_type);
	return true;
}

// A declared type that is, or wraps, one of the template's own type parameters
// or an `auto`/`decltype(auto)` placeholder. The wrapper spelling is part of
// the ABI form, so `T*` is dependent even though the base TypeIndex is `T`'s.
inline bool isItaniumDeducedNonTypeParameter(const TypeSpecifierNode& type, std::span<const TemplateParameterNode> parameters) {
	return type.has_template_parameter_decl() || isPlaceholderAutoType(type.category()) || type.has_dependent_name_type() ||
		tryGetItaniumNonTypeParameterTypeIndex(type, parameters).has_value();
}

// [temp.param]/6 removes top-level cv from a non-type parameter declaration, and
// <expr-primary> uses the argument's converted type. An `auto` parameter keeps
// the argument's own type; a declaration built on a type parameter substitutes
// the concrete type argument inside the declared pointer/array/cv shape, so
// `T*` with `T = int` spells `int*` rather than `nullptr_t`.
inline std::optional<TypeId> tryResolveItaniumNonTypeLiteralType(CanonicalTypeTable& table, const TypeSpecifierNode& declared_type,
	TemplateDeclId primary_id, const TemplateTypeArg& argument, const ItaniumFreeTemplateArgumentView& view) {
	if (isAmbiguousItaniumArrayPointerSyntax(declared_type)) {
		return std::nullopt;
	}
	if (declared_type.has_template_parameter_decl() || tryGetItaniumNonTypeParameterTypeIndex(declared_type, view.parameters).has_value()) {
		const std::optional<uint32_t> parameter_index =
			tryResolveItaniumTemplateParameterIndexForType(table, declared_type, primary_id, view.parameters);
		if (!parameter_index.has_value()) {
			return std::nullopt;
		}
		const std::optional<TypeId> substituted = tryResolveItaniumTypeParameterArgumentType(table, *parameter_index, view);
		if (!substituted.has_value()) {
			return std::nullopt;
		}
		return tryImportItaniumShapedTypeWithoutTopLevelCv(table, declared_type, *substituted);
	}
	const TypeSpecifierNode literal_type = isPlaceholderAutoType(declared_type.category())
		? makeTypeSpecifierFromTemplateTypeArg(argument, Token{})
		: declared_type;
	if (isAmbiguousItaniumArrayPointerSyntax(literal_type)) {
		return std::nullopt;
	}
	return tryImportItaniumTypeWithoutTopLevelCv(table, literal_type);
}

// The literal's signedness follows its type. An enumeration uses its published
// underlying type: `enum BigEnum : unsigned long long` keeps the full unsigned
// bit pattern instead of a negative spelling.
inline std::optional<bool> tryResolveItaniumLiteralIsSigned(CanonicalTypeTable& table, TypeId type) {
	const CanonicalTypeNode node = table.node(type);
	if (node.kind == CanonicalTypeKind::Builtin) {
		return canonicalBuiltinIsSigned(node.builtin);
	}
	if (node.kind != CanonicalTypeKind::Enum) {
		return std::nullopt;
	}
	const EntityId entity = table.enumEntity(type);
	if (!table.hasEnumLayout(entity)) {
		return std::nullopt;
	}
	const CanonicalTypeNode underlying = table.node(table.enumLayout(entity).underlying_type);
	if (underlying.kind != CanonicalTypeKind::Builtin) {
		return std::nullopt;
	}
	return canonicalBuiltinIsSigned(underlying.builtin);
}

// A pointer-like literal type spells a null literal as `L <type> 0 E`; only
// nullptr_t itself uses `Dn`.
inline bool isItaniumNullPointerLiteralType(CanonicalTypeTable& table, TypeId type) {
	TypeId current = type;
	for (;;) {
		const CanonicalTypeNode node = table.node(current);
		if (node.kind != CanonicalTypeKind::Qualified) {
			return node.kind == CanonicalTypeKind::Pointer || node.kind == CanonicalTypeKind::MemberObjectPointer ||
				node.kind == CanonicalTypeKind::MemberFunctionPointer || node.kind == CanonicalTypeKind::Function;
		}
		current = node.child;
	}
}

inline bool isItaniumNullptrBuiltin(CanonicalTypeTable& table, TypeId type) {
	TypeId current = type;
	for (;;) {
		const CanonicalTypeNode node = table.node(current);
		if (node.kind == CanonicalTypeKind::Qualified) {
			current = node.child;
			continue;
		}
		return node.kind == CanonicalTypeKind::Builtin && node.builtin == CanonicalBuiltinKind::Nullptr;
	}
}

// Encode the value part of a non-type template argument.
inline bool tryAppendItaniumNonTypeLiteral(ItaniumManglingCtx& output, CanonicalTypeTable& table, const TypeSpecifierNode& declared_type,
	const TemplateTypeArg& argument, TemplateDeclId primary_id, const ItaniumFreeTemplateArgumentView& view) {
	const FlashCpp::NonTypeValueIdentity identity = argument.valueIdentity();
	if (identity.is_dependent) {
		return false;
	}
	const std::optional<TypeId> literal = tryResolveItaniumNonTypeLiteralType(table, declared_type, primary_id, argument, view);
	if (!literal.has_value() || !isItaniumEncodableCanonicalType(table, *literal)) {
		return false;
	}
	const TypeId literal_type = *literal;
	const auto append_null_literal = [&]() -> bool {
		output += 'L';
		appendCanonicalItaniumTypeCodeWithSubstitution(output, table, literal_type);
		output += '0';
		output += 'E';
		return true;
	};
	if (identity.kind == FlashCpp::NonTypeValueIdentityKind::Nullptr) {
		if (isItaniumNullptrBuiltin(table, literal_type)) {
			output += "LDn0E";
			return true;
		}
		return append_null_literal();
	}
	if (identity.kind == FlashCpp::NonTypeValueIdentityKind::Integral) {
		// A null pointer or null member pointer reaches this path as an integral
		// zero retargeted to the declared pointer-like parameter type.
		if (identity.value == 0 && !declared_type.is_reference() && isItaniumNullPointerLiteralType(table, literal_type)) {
			return append_null_literal();
		}
		const std::optional<bool> signed_literal = tryResolveItaniumLiteralIsSigned(table, literal_type);
		if (!signed_literal.has_value()) {
			return false;
		}
		output += 'L';
		appendCanonicalItaniumTypeCodeWithSubstitution(output, table, literal_type);
		if (*signed_literal && identity.value < 0) {
			output += 'n';
			output += static_cast<uint64_t>(0) - static_cast<uint64_t>(identity.value);
		} else {
			output += static_cast<uint64_t>(identity.value);
		}
		output += 'E';
		return true;
	}
	if (identity.kind == FlashCpp::NonTypeValueIdentityKind::MemberPointer) {
		if (!identity.isNullMemberPointer()) {
			return false;
		}
		return append_null_literal();
	}
	if (identity.kind == FlashCpp::NonTypeValueIdentityKind::ObjectPointer ||
		identity.kind == FlashCpp::NonTypeValueIdentityKind::FunctionPointer) {
		// Non-null symbol identities need a complete external-name encoding; the
		// instantiation keeps the legacy spelling until that payload is proven.
		if (identity.entity_name.isValid() || identity.object_target) {
			return false;
		}
		return append_null_literal();
	}
	return false;
}

inline bool tryAppendItaniumFreeTemplateNonTypeArgument(ItaniumManglingCtx& output, CanonicalTypeTable& table, const TypeSpecifierNode& declared_type,
	const TemplateTypeArg& argument, TemplateDeclId primary_id, const ItaniumFreeTemplateArgumentView& view) {
	if (isItaniumDeducedNonTypeParameter(declared_type, view.parameters)) {
		output += "Tn";
		if (!tryAppendItaniumTemplateParameterDeclType(output, table, declared_type, primary_id, view.parameters)) {
			return false;
		}
	}
	return tryAppendItaniumNonTypeLiteral(output, table, declared_type, argument, primary_id, view);
}

inline bool tryAppendItaniumFreeTemplateTypeArgument(ItaniumManglingCtx& output, CanonicalTypeTable& table, const TemplateTypeArg& argument) {
	if (!argument.isTypeArgument() || argument.is_pack || argument.is_dependent || argument.dependent_name.isValid()) {
		return false;
	}
	TypeSpecifierNode syntax = makeTypeSpecifierFromTemplateTypeArg(argument, Token{});
	if (isAmbiguousItaniumArrayPointerSyntax(syntax)) {
		return false;
	}
	if (syntax.has_member_class() && !syntax.has_member_class_entity() && !syntax.has_member_class_type_id()) {
		// A deduced member-pointer argument carries only the declaring class
		// spelling; recover its published entity before importing the callable.
		const TypeInfo* owner_info = tryResolvePublishedMemberPointerOwnerTypeInfo(EntityId{}, TypeId{}, syntax);
		const StructTypeInfo* owner_layout = owner_info != nullptr ? owner_info->getStructInfo() : nullptr;
		if (owner_layout != nullptr && owner_layout->declaration_node != nullptr && owner_layout->declaration_node->has_entity_id()) {
			syntax.set_member_class_entity(owner_layout->declaration_node->entity_id());
		}
	}
	const CanonicalTypeImport imported = importItaniumNominalType(table, syntax);
	if (imported.status != CanonicalTypeImportStatus::Supported || !isItaniumEncodableCanonicalType(table, imported.type)) {
		return false;
	}
	appendCanonicalItaniumTypeCodeWithSubstitution(output, table, imported.type);
	return true;
}

// A concrete template-template argument encodes its published <template-prefix>
// only: no class/union tag and no specialization args. Both namespace-owned
// and template-owned primaries resolve from TemplateDeclId plus the concrete
// enclosing specialization TypeId, never from a registry or $hash spelling.
inline bool tryAppendItaniumFreeTemplateTemplateArgument(ItaniumManglingCtx& output, CanonicalTypeTable& table,
	const TemplateTypeArg& argument) {
	if (!argument.is_template_template_arg || argument.is_dependent || argument.is_pack || !argument.template_decl_id) {
		return false;
	}
	const std::optional<CanonicalTemplateTemplateArgumentName> resolved =
		tryGetPublishedTemplateTemplateArgumentName(argument.template_decl_id, argument.template_owner_specialization);
	if (!resolved.has_value()) {
		return false;
	}
	return tryAppendItaniumPublishedTemplateTemplateArgument<ItaniumManglingCtx, true>(output, table, *resolved);
}

inline bool tryAppendItaniumFreeTemplateArgumentPack(ItaniumManglingCtx& output, CanonicalTypeTable& table,
	const TemplateParameterNode& parameter, std::span<const TemplateTypeArg> arguments, TemplateDeclId primary_id,
	const ItaniumFreeTemplateArgumentView& view) {
	const bool is_type_pack = parameter.kind() == TemplateParameterKind::Type;
	const bool is_template_pack = parameter.kind() == TemplateParameterKind::Template;
	if (!is_type_pack && !is_template_pack && !parameter.has_type()) {
		return false;
	}
	if (is_template_pack && arguments.empty()) {
		// An empty TTP pack needs its nested <template-param-decl> prefix
		// (`Tp Tt <nested-decl>* E`) before `JE`; fail closed instead of
		// publishing a name that demangles as a type parameter pack.
		return false;
	}
	if (!is_type_pack && !is_template_pack) {
		const TypeSpecifierNode& declared_type = parameter.type_specifier_node();
		// The natural parameter for an argument pack is `typename...`; every other
		// pack declaration (and every empty deduced pack) is spelled explicitly.
		if (isItaniumDeducedNonTypeParameter(declared_type, view.parameters) || arguments.empty()) {
			output += "Tp";
			output += "Tn";
			if (!tryAppendItaniumTemplateParameterDeclType(output, table, declared_type, primary_id, view.parameters)) {
				return false;
			}
		}
	}
	output += 'J';
	for (const TemplateTypeArg& argument : arguments) {
		if (!doesItaniumFreeTemplateArgumentMatchParameter(parameter, argument)) {
			return false;
		}
		if (is_template_pack) {
			if (!tryAppendItaniumFreeTemplateTemplateArgument(output, table, argument)) {
				return false;
			}
		} else if (is_type_pack) {
			if (!tryAppendItaniumFreeTemplateTypeArgument(output, table, argument)) {
				return false;
			}
		} else if (!tryAppendItaniumNonTypeLiteral(output, table, parameter.type_specifier_node(), argument, primary_id, view)) {
			// The pack's parameter declaration was encoded once before `J`; its
			// elements carry only the literal, exactly like clang's nested call.
			return false;
		}
	}
	output += 'E';
	return true;
}

// Encode one return or parameter type of the primary's dependent signature.
// Template parameter references stay symbolic, pack expansions re-add `Dp`,
// and concrete types go through the canonical Itanium type encoder.
inline bool tryAppendItaniumTemplateSignatureType(ItaniumManglingCtx& output, CanonicalTypeTable& table, const TypeSpecifierNode& type,
	bool is_pack_expansion, TemplateDeclId primary_id, size_t parameter_count) {
	if (is_pack_expansion) {
		if (!type.has_template_parameter_decl()) {
			return false;
		}
		const std::optional<std::string> inner = itaniumTemplateParameterReferenceKey(type, primary_id, parameter_count);
		if (!inner) {
			return false;
		}
		const std::string key = "Dp" + *inner;
		if (output.tryEmitSubstitution(key)) {
			return true;
		}
		output += "Dp";
		if (!tryAppendItaniumTemplateParameterReference(output, type, primary_id, parameter_count)) {
			return false;
		}
		output.addSubstitution(key);
		return true;
	}
	// Unqualified and wrapped template-parameter references (`T`, `T*`, `T&`,
	// `const T&`) import canonically; the encoder emits their cv/pointer/
	// reference constructors around the depth-zero parameter reference.
	if (isAmbiguousItaniumArrayPointerSyntax(type)) {
		return false;
	}
	const CanonicalTypeImport imported = importItaniumNominalType(table, type);
	if (imported.status != CanonicalTypeImportStatus::Supported || !isItaniumEncodableCanonicalType(table, imported.type) ||
		!table.dependsOnlyOnTemplateParameters(imported.type, primary_id)) {
		return false;
	}
	appendCanonicalItaniumTypeCodeWithSubstitution(output, table, imported.type);
	return true;
}

// For a function template, the return and parameter types come from the selected
// primary. For example, f<int>(int) from int f(T) ends in IiEiT_.
inline MangledName tryGenerateItaniumFunctionTemplateInstantiationName(const TemplateFunctionDeclarationNode& primary,
	const FunctionDeclarationNode& function, std::span<const TemplateTypeArg> args) {
	itaniumAnonymousNamespaceComponentSignal() = false;
	const FunctionDeclarationNode& pattern = primary.function_decl_node();
	const auto& parameters = primary.template_parameters();
	if (!primary.has_template_decl_id() || primary.has_requires_clause() || pattern.has_trailing_return_type_position() ||
		pattern.is_hidden_friend() || function.linkage() == Linkage::C) {
		return {};
	}
	if (args.empty() && std::ranges::none_of(parameters, [](const TemplateParameterNode& parameter) { return parameter.is_variadic(); })) {
		return {};
	}
	for (const TemplateParameterNode& parameter : parameters) {
		// Constrained parameters need ABI forms this slice does not publish yet.
		if (parameter.has_concept_constraint()) {
			return {};
		}
	}
	size_t pack_index = parameters.size();
	size_t fixed_count = 0;
	if (!resolveItaniumFreeTemplateArgumentLayout(parameters, args, pack_index, fixed_count)) {
		return {};
	}
	FrontendContext& frontend = requireFrontendContext();
	const TemplateDeclId primary_id = primary.template_decl_id();
	const auto owner = frontend.templateDecls().primaryFunctionTemplateOwner(primary_id);
	const auto name = frontend.templateDecls().primaryFunctionTemplateName(primary_id);
	if (!owner || !name) {
		return {};
	}
	const NamespaceHandle ns = namespaceHandleFromOwnerId(*owner);
	const bool member = isClassOrTemplateOwnedOwnerId(*owner);
	if (!isOrdinaryAbiFunctionName(name->view())) {
		return {};
	}

	CanonicalTypeTable& table = frontend.canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	std::vector<TypeId> chain;
	if (member) {
		// Owner-dependent non-type parameter declarations need the enclosing bindings too.
		if (std::ranges::any_of(parameters, [](const TemplateParameterNode& parameter) { return parameter.kind() != TemplateParameterKind::Type; })) {
			return {};
		}
		const TypeInfo* info = tryGetTypeInfo(function.access_owner_type_index());
		if (info == nullptr || info->isDependentPlaceholder() || findPublishedMemberTemplate(info, primary_id, OverloadableOperator::None) == nullptr) {
			return {};
		}
		const auto owner_type = tryImportCanonicalItaniumMemberOwner(table, *info);
		if (!owner_type || !tryBuildCanonicalItaniumOwnerChain(table, *owner_type, chain)) {
			return {};
		}
	} else if (!ns.isValid() || pattern.is_member_function() || pattern.is_static() || function.is_member_function()) {
		return {};
	}
	StringBuilder builder;
	ItaniumManglingCtx context(builder);
	context += "_Z";
	const ItaniumFreeTemplateArgumentView view{parameters, args, pack_index, fixed_count};
	bool supported_arguments = false;
	const auto append_arguments = [&](ItaniumManglingCtx& output) {
		output += 'I';
		for (size_t parameter_index = 0; parameter_index < parameters.size(); ++parameter_index) {
			const ItaniumFreeTemplateArgumentGroup group =
				itaniumFreeTemplateArgumentGroup(parameter_index, parameters, args, pack_index, fixed_count);
			const TemplateParameterNode& parameter = parameters[parameter_index];
			const std::span<const TemplateTypeArg> group_arguments = args.subspan(group.first_argument, group.argument_count);
			for (const TemplateTypeArg& argument : group_arguments) {
				if (!doesItaniumFreeTemplateArgumentMatchParameter(parameter, argument)) {
					return;
				}
			}
			if (parameter.is_variadic()) {
				if (!tryAppendItaniumFreeTemplateArgumentPack(output, table, parameter, group_arguments, primary_id, view)) {
					return;
				}
				continue;
			}
			if (group_arguments.size() != 1) {
				return;
			}
			if (parameter.kind() == TemplateParameterKind::Type) {
				if (!tryAppendItaniumFreeTemplateTypeArgument(output, table, group_arguments.front())) {
					return;
				}
				continue;
			}
			if (parameter.kind() == TemplateParameterKind::Template) {
				if (!tryAppendItaniumFreeTemplateTemplateArgument(output, table, group_arguments.front())) {
					return;
				}
				continue;
			}
			if (!parameter.has_type() || !tryAppendItaniumFreeTemplateNonTypeArgument(output, table, parameter.type_specifier_node(),
					group_arguments.front(), primary_id, view)) {
				return;
			}
		}
		output += 'E';
		supported_arguments = true;
	};
	if (member) {
		const auto qualifiers = itaniumMemberQualifierPrefix(memberFunctionCV(function), function.function_reference_qualifier());
		appendCanonicalItaniumNameChainWithSuffix<ItaniumManglingCtx, true>(context, table, canonicalItaniumRootNamespace(table, chain.front()), chain,
			qualifiers, true, [&](ItaniumManglingCtx& output, std::string& prefix) {
				const size_t owner_length = prefix.size();
				StringBuilder literal(gTemporaryChunkedStringAllocator);
				literal.append(static_cast<uint64_t>(name->view().size())).append(name->view());
				prefix += literal.preview();
				literal.reset();
				output += std::string_view(prefix).substr(owner_length);
				output.addSubstitution(std::move(prefix));
				append_arguments(output);
			});
	} else {
		const StringHandle qualified_name = gNamespaceRegistry.buildQualifiedIdentifier(ns, *name);
		appendItaniumTemplateIdName(context, qualified_name.view(), std::nullopt, append_arguments, ItaniumTemplateIdNesting::Inferred);
	}
	if (!supported_arguments) {
		builder.reset();
		return {};
	}
	if (!tryAppendItaniumTemplateSignatureType(context, table, pattern.decl_node().type_specifier_node().without_top_level_cv(), false, primary_id,
			parameters.size())) {
		builder.reset();
		return {};
	}
	for (const ASTNode& parameter_node : pattern.parameter_nodes()) {
		if (!parameter_node.is<DeclarationNode>()) {
			builder.reset();
			return {};
		}
		const DeclarationNode& declaration = parameter_node.as<DeclarationNode>();
		const TypeSpecifierNode adjusted = declaration.type_specifier_node().adjusted_function_parameter_type();
		const bool is_pack_expansion = declaration.is_parameter_pack() || declaration.type_specifier_node().is_pack_expansion();
		if (!tryAppendItaniumTemplateSignatureType(context, table, adjusted, is_pack_expansion, primary_id, parameters.size())) {
			builder.reset();
			return {};
		}
	}
	if (pattern.is_variadic()) {
		context += 'z';
	} else if (pattern.parameter_nodes().empty()) {
		context += 'v';
	}
	return commitItaniumFunctionMangledName(builder, context);
}

inline void trySetFunctionTemplateInstantiationName(const TemplateFunctionDeclarationNode& primary, FunctionDeclarationNode& function,
	std::span<const TemplateTypeArg> args) {
	const auto name = g_mangling_style == ManglingStyle::MSVC ? tryGenerateMsvcFunctionTemplateInstantiationName(primary, function, args)
		: tryGenerateItaniumFunctionTemplateInstantiationName(primary, function, args);
	if (!name.empty()) {
		function.set_mangled_name(name.view(), FunctionDeclarationNode::MangledNameKind::CanonicalTemplateInstantiation);
	}
}

// Generate mangled name with TYPE template arguments (e.g., sum<int>, sum<int, int>)
// Used for function template specializations with type parameters
inline MangledName generateMangledNameWithTypeTemplateArgs(std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, std::span<const TemplateTypeArg> type_template_args, bool is_variadic, StringHandle struct_name,
	std::span<const std::string_view> namespace_path, bool is_const_method, ReferenceQualifier function_ref_qualifier) {
	if (func_name == "main" && !struct_name.isValid() && namespace_path.empty()) {
		StringBuilder builder;
		builder.append("main");
		return MangledName(builder.commit());
	}

	// Use Itanium ABI for template specializations (most portable)
	if (g_mangling_style == ManglingStyle::Itanium) {
		StringBuilder builder;
		itaniumAnonymousNamespaceComponentSignal() = false;
		generateItaniumMangledNameWithTypeTemplateArgs(builder, func_name, return_type, param_types,
													   type_template_args, is_variadic, struct_name, namespace_path, is_const_method, function_ref_qualifier);
		return commitItaniumPlainFunctionMangledName(builder);
	}

	return generateMsvcFunctionTemplateMangledName(func_name, return_type, param_types, type_template_args, is_variadic, struct_name,
		buildNamespaceHandleFromViews(namespace_path), is_const_method, function_ref_qualifier);
}

inline MangledName generateMangledNameWithTypeTemplateArgs(std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, std::span<const TemplateTypeArg> type_template_args, bool is_variadic, StringHandle struct_name,
	std::span<const std::string_view> namespace_path, bool is_const_method) {
	return generateMangledNameWithTypeTemplateArgs(func_name, return_type, param_types, type_template_args, is_variadic, struct_name, namespace_path,
		is_const_method, ReferenceQualifier::None);
}

inline MangledName generateMangledNameWithTypeTemplateArgs(std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, std::span<const TemplateTypeArg> type_template_args, bool is_variadic, StringHandle struct_name,
	NamespaceHandle namespace_handle, bool is_const_method, ReferenceQualifier function_ref_qualifier) {
	if (g_mangling_style == ManglingStyle::Itanium) {
		return generateMangledNameWithTypeTemplateArgs(func_name, return_type, param_types, type_template_args, is_variadic, struct_name,
			buildNamespacePathFromHandle(namespace_handle), is_const_method, function_ref_qualifier);
	}
	return generateMsvcFunctionTemplateMangledName(func_name, return_type, param_types, type_template_args, is_variadic, struct_name,
		namespace_handle, is_const_method, function_ref_qualifier);
}

inline MangledName generateMangledNameWithTypeTemplateArgs(std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, std::span<const TemplateTypeArg> type_template_args, bool is_variadic, StringHandle struct_name,
	NamespaceHandle namespace_handle, bool is_const_method) {
	return generateMangledNameWithTypeTemplateArgs(func_name, return_type, param_types, type_template_args, is_variadic, struct_name, namespace_handle,
		is_const_method, ReferenceQualifier::None);
}

// Unified dispatch helper for function-template explicit specializations.
//
// Inspects the full explicit-specialization argument list, extracts non-type
// integral values, detects mixed type/non-type lists (not yet supported), and
// routes to the appropriate low-level mangler.  Both parser phases that
// register member and free-function specializations should call this instead of
// duplicating the dispatch logic.
//
// Throws CompileError for mixed type/non-type argument lists, and InternalError
// if the list is unexpectedly empty.
inline MangledName generateMangledNameForSpecialization(std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, std::span<const TemplateTypeArg> all_template_args, bool is_variadic, StringHandle struct_name,
	NamespaceHandle namespace_handle, bool is_const_method, ReferenceQualifier function_ref_qualifier) {
	std::vector<int64_t> non_type_values;
	size_t num_type_args = 0;
	for (const auto& arg : all_template_args) {
		if (arg.is_value) {
			non_type_values.push_back(arg.value);
		} else {
			++num_type_args;
		}
	}

	if (!non_type_values.empty() && num_type_args > 0) {
		throw CompileError(std::string("mixed type and non-type template arguments in specialization '")
						   + std::string(func_name)
						   + "' are not yet supported");
	}

	if (!non_type_values.empty()) {
		return generateMangledNameWithTemplateArgs(func_name, return_type, param_types, non_type_values, is_variadic, struct_name, namespace_handle,
			is_const_method, function_ref_qualifier);
	}

	if (!all_template_args.empty()) {
		return generateMangledNameWithTypeTemplateArgs(func_name, return_type, param_types, all_template_args, is_variadic, struct_name, namespace_handle,
			is_const_method, function_ref_qualifier);
	}

	throw InternalError(std::string("function-template specialization '")
						+ std::string(func_name)
						+ "' has no template arguments");
}

inline MangledName generateMangledNameForSpecialization(std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, std::span<const TemplateTypeArg> all_template_args, bool is_variadic, StringHandle struct_name,
	NamespaceHandle namespace_handle, bool is_const_method) {
	return generateMangledNameForSpecialization(func_name, return_type, param_types, all_template_args, is_variadic, struct_name, namespace_handle,
		is_const_method, ReferenceQualifier::None);
}

inline MangledName generateMangledName(
	std::string_view func_name,
	const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types,
	bool is_variadic,
	StringHandle struct_name,
	NamespaceHandle namespace_handle,
	Linkage linkage,
	bool is_const_method) {
	return generateMangledName(func_name, return_type, param_types, is_variadic, struct_name, buildNamespacePathFromHandle(namespace_handle), linkage,
		is_const_method, ReferenceQualifier::None, false, ConstructorVariant::Complete);
}

inline MangledName generateMangledName(
	std::string_view func_name,
	const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types,
	bool is_variadic,
	StringHandle struct_name,
	NamespaceHandle namespace_handle,
	Linkage linkage,
	bool is_const_method,
	bool is_static_member) {
	return generateMangledName(func_name, return_type, param_types, is_variadic, struct_name, buildNamespacePathFromHandle(namespace_handle), linkage,
		is_const_method, ReferenceQualifier::None, is_static_member, ConstructorVariant::Complete);
}

inline MangledName generateMangledName(
	std::string_view func_name,
	const TypeSpecifierNode& return_type,
	std::span<const ASTNode> param_nodes,
	bool is_variadic,
	StringHandle struct_name,
	NamespaceHandle namespace_handle,
	Linkage linkage,
	bool is_const_method) {
	return generateMangledName(func_name, return_type, param_nodes, is_variadic, struct_name, buildNamespacePathFromHandle(namespace_handle), linkage,
		is_const_method, ReferenceQualifier::None, false, ConstructorVariant::Complete);
}

inline MangledName generateMangledName(
	std::string_view func_name,
	const TypeSpecifierNode& return_type,
	std::span<const ASTNode> param_nodes,
	bool is_variadic,
	StringHandle struct_name,
	NamespaceHandle namespace_handle,
	Linkage linkage,
	bool is_const_method,
	bool is_static_member) {
	return generateMangledName(func_name, return_type, param_nodes, is_variadic, struct_name, buildNamespacePathFromHandle(namespace_handle), linkage,
		is_const_method, ReferenceQualifier::None, is_static_member, ConstructorVariant::Complete);
}
inline MangledName generateMangledName(std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, bool is_variadic, StringHandle struct_name, NamespaceHandle namespace_handle, Linkage linkage,
	bool is_const_method, ReferenceQualifier function_ref_qualifier, bool is_static_member, ConstructorVariant constructor_variant) {
	return generateMangledName(func_name, return_type, param_types, is_variadic, struct_name, buildNamespacePathFromHandle(namespace_handle), linkage,
		is_const_method, function_ref_qualifier, is_static_member, constructor_variant);
}

inline MangledName generateMangledName(std::string_view func_name, const TypeSpecifierNode& return_type, std::span<const ASTNode> param_nodes,
	bool is_variadic, StringHandle struct_name, NamespaceHandle namespace_handle, Linkage linkage, bool is_const_method,
	ReferenceQualifier function_ref_qualifier, bool is_static_member, ConstructorVariant constructor_variant) {
	return generateMangledName(func_name, return_type, param_nodes, is_variadic, struct_name, buildNamespacePathFromHandle(namespace_handle), linkage,
		is_const_method, function_ref_qualifier, is_static_member, constructor_variant);
}

inline MangledName generateMangledName(std::string_view func_name, const TypeSpecifierNode& return_type,
	std::span<const TypeSpecifierNode> param_types, bool is_variadic, StringHandle struct_name, NamespaceHandle namespace_handle, Linkage linkage,
	bool is_const_method, bool is_static_member, ReferenceQualifier function_ref_qualifier) {
	return generateMangledName(func_name, return_type, param_types, is_variadic, struct_name, namespace_handle, linkage, is_const_method,
		function_ref_qualifier, is_static_member, ConstructorVariant::Complete);
}

inline MangledName generateMangledName(std::string_view func_name, const TypeSpecifierNode& return_type, std::span<const ASTNode> param_nodes,
	bool is_variadic, StringHandle struct_name, NamespaceHandle namespace_handle, Linkage linkage, bool is_const_method, bool is_static_member,
	ReferenceQualifier function_ref_qualifier) {
	return generateMangledName(func_name, return_type, param_nodes, is_variadic, struct_name, namespace_handle, linkage, is_const_method,
		function_ref_qualifier, is_static_member, ConstructorVariant::Complete);
}

// A special member's owner must come from published canonical identity. An
// invalid import is mangling input corruption; an unmigrated owner such as a
// member-owned alias specialization keeps the existing narrow spelling path.
inline TypeId tryImportCanonicalSpecialMemberOwner(CanonicalTypeTable& table, const TypeInfo& owner) {
	StringBuilder probe_builder;
	MsvcManglingCtx probe(probe_builder, table, true);
	const TypeId imported = probe.tryImportEncodableOwner(owner);
	probe_builder.reset();
	return imported;
}

// An Itanium operator= gets the same canonical owner as a constructor, but its
// unqualified name is the aS operator code. The owner TypeId decides the whole
// nested-name chain, so an instantiated registry spelling cannot reach the
// symbol; parameters still use the ordinary Itanium type encoder against the
// substitution table that the owner populated. Missing canonical facts fail
// closed and leave the caller on its existing narrow compatibility path.
inline std::optional<MangledName> tryGenerateCanonicalItaniumAssignmentName(CanonicalTypeTable& table, TypeId owner_type,
	const FunctionDeclarationNode& function) {
	itaniumAnonymousNamespaceComponentSignal() = false;
	if (function.parameter_nodes().size() != 1) {
		return std::nullopt;
	}
	const ASTNode& parameter = function.parameter_nodes().front();
	const TypeSpecifierNode* parameter_type = parameter.get_if<DeclarationNode>() != nullptr
		? &parameter.as<DeclarationNode>().type_specifier_node() : parameter.get_if<TypeSpecifierNode>();
	if (parameter_type == nullptr) {
		return std::nullopt;
	}
	StringBuilder builder;
	ItaniumManglingCtx context(builder);
	context += "_Z";
	if (!tryAppendCanonicalItaniumSpecialMemberOwner(context, table, owner_type, "aS")) {
		builder.reset();
		return std::nullopt;
	}
	appendItaniumTypeCode(context, *parameter_type, true);
	return commitItaniumFunctionMangledName(builder, context);
}

// The semantic call bridge and codegen both use the canonical assignment name.
inline MangledName tryGenerateMsvcAssignmentName(const FunctionDeclarationNode& function) {
	FlashCpp::ManglingTelemetryScope telemetry_scope;
	if (g_mangling_style == ManglingStyle::Itanium && function.is_member_function() && !function.is_template_pattern() &&
		function.decl_node().identifier_token().value() == "operator=") {
		if (const TypeInfo* const owner = tryGetTypeInfo(function.access_owner_type_index()); owner != nullptr) {
			CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
			const std::optional<TypeId> owner_type = tryImportCanonicalItaniumMemberOwner(table, *owner);
			if (owner_type.has_value() && *owner_type) {
				if (const auto canonical = tryGenerateCanonicalItaniumAssignmentName(table, *owner_type, function); canonical.has_value()) {
					return *canonical;
				}
			}
		}
		return {};
	}
	if (g_mangling_style != ManglingStyle::MSVC || !function.is_member_function() ||
		function.decl_node().identifier_token().value() != "operator=" || function.parameter_nodes().size() != 1) {
		return {};
	}
	const TypeInfo* const owner = tryGetTypeInfo(function.access_owner_type_index());
	const StructTypeInfo* const record = owner != nullptr ? owner->getStructInfo() : nullptr;
	if (record == nullptr) {
		return {};
	}
	for (const auto& member : record->member_functions) {
		if (!isAssignOperator(member.operator_kind) || member.function_decl.get_if<FunctionDeclarationNode>() != &function) {
			continue;
		}
		const auto& parameter = function.parameter_nodes().front().as<DeclarationNode>().type_specifier_node();
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		const TypeId owner_type = tryImportCanonicalSpecialMemberOwner(table, *owner);
		if (!owner_type) {
			return {};
		}
		StringBuilder builder;
		MsvcManglingCtx context(builder, table, true);
		const auto virtuality = member.is_virtual || member.is_override ? MsvcMemberFunctionKind::Virtual : MsvcMemberFunctionKind::NonVirtual;
		if (!context.tryAppendSpecialMemberHead("??4", owner_type, member.access, member.ref_qualifier, member.cv_qualifier, function.calling_convention(),
			virtuality)) {
			builder.reset();
			return {};
		}
		context.appendSyntaxType(function.decl_node().type_specifier_node(), MsvcTypeUse::Result);
		context.appendSyntaxType(parameter, MsvcTypeUse::Parameter);
		context.appendFunctionEnd(false, false, false);
		return MangledName(builder.commit());
	}
	return {};
}

// Generate mangled name from a FunctionDeclarationNode
// This is the main entry point for generating mangled names during parsing
// The function extracts all necessary information from the AST node
inline MangledName generateMangledNameFromNode(const FunctionDeclarationNode& func_node, std::span<const std::string_view> namespace_path) {
	if (const auto assignment = tryGenerateMsvcAssignmentName(func_node); !assignment.empty()) {
		return assignment;
	}
	const DeclarationNode& decl_node = func_node.decl_node();
	const TypeSpecifierNode& return_type = decl_node.type_specifier_node();
	std::string_view func_name = decl_node.identifier_token().value();

	// Get struct name for member functions
	StringHandle struct_name = func_node.is_member_function()
		? StringTable::getOrInternStringHandle(func_node.parent_struct_name())
		: StringHandle{};

	// Use the overload that accepts parameter nodes directly
	// Pass linkage from the function node
	return generateMangledName(func_name, return_type, func_node.parameter_nodes(), func_node.is_variadic(), struct_name, namespace_path,
		func_node.linkage(), func_node.is_const_member_function(), func_node.function_reference_qualifier(), func_node.is_static(),
		ConstructorVariant::Complete);
}

inline MangledName generateMangledNameFromNode(
	const FunctionDeclarationNode& func_node,
	NamespaceHandle namespace_handle) {
	return generateMangledNameFromNode(func_node, buildNamespacePathFromHandle(namespace_handle));
}

// =============================================================================
// MSVC-Specific Mangling Functions
// NOTE: These should generally not be called directly. Use generateMangledNameFromNode()
// or generateMangledName() which automatically select the correct mangling style.
// =============================================================================

// Generate MSVC mangled name for a constructor
// MSVC mangles constructors as ??0ClassName@Namespace@@... where 0 is the constructor marker
// This is called internally by generateMangledNameFromNode(ConstructorDeclarationNode) when
// g_mangling_style == ManglingStyle::MSVC
inline MangledName generateMSVCMangledNameForConstructor(
	std::string_view struct_name,
	std::span<const TypeSpecifierNode> param_types,
	std::span<const std::string_view> namespace_path) {
	StringBuilder builder;

	builder.append("??0");  // Constructor marker in MSVC mangling

	// Handle nested classes: "Outer::Inner" -> "Inner@Outer"
	std::string_view remaining = struct_name;
	size_t sep_pos;
	while ((sep_pos = remaining.rfind("::")) != std::string_view::npos) {
		builder.append(remaining.substr(sep_pos + 2));
		builder.append('@');
		remaining = remaining.substr(0, sep_pos);
	}
	builder.append(remaining);  // Append the first (outermost) part

	// Add namespace path if present
	for (auto it = namespace_path.rbegin(); it != namespace_path.rend(); ++it) {
		builder.append('@');
		builder.append(*it);
	}

	builder.append("@@QEAA@");

	// Add parameter type codes
	for (const auto& param_type : param_types) {
		appendParameterTypeCode(builder, param_type);
	}

	builder.append(param_types.empty() ? "XZ" : "@Z");

	return MangledName(builder.commit());
}

// Overload that accepts parameter nodes directly to avoid creating a temporary vector
inline MangledName generateMSVCMangledNameForConstructor(
	std::string_view struct_name,
	std::span<const ASTNode> param_nodes,
	std::span<const std::string_view> namespace_path) {
	StringBuilder builder;

	builder.append("??0");  // Constructor marker in MSVC mangling

	// Handle nested classes: "Outer::Inner" -> "Inner@Outer"
	std::string_view remaining = struct_name;
	size_t sep_pos;
	while ((sep_pos = remaining.rfind("::")) != std::string_view::npos) {
		builder.append(remaining.substr(sep_pos + 2));
		builder.append('@');
		remaining = remaining.substr(0, sep_pos);
	}
	builder.append(remaining);  // Append the first (outermost) part

	// Add namespace path if present
	for (auto it = namespace_path.rbegin(); it != namespace_path.rend(); ++it) {
		builder.append('@');
		builder.append(*it);
	}

	builder.append("@@QEAA@");

	// Add parameter type codes directly from param nodes
	for (const auto& param : param_nodes) {
		const DeclarationNode& param_decl = param.as<DeclarationNode>();
		appendParameterTypeCode(builder, param_decl.type_specifier_node());
	}

	builder.append(param_nodes.empty() ? "XZ" : "@Z");

	return MangledName(builder.commit());
}

template <typename ParameterNode>
inline MangledName generateMangledNameForConstructorForCurrentStyle(
	StringHandle struct_name,
	std::span<const ParameterNode> param_types,
	std::span<const std::string_view> namespace_path,
	ConstructorVariant constructor_variant) {
	FlashCpp::ManglingTelemetryScope telemetry_scope;
	const std::string_view qualified_name = StringTable::getStringView(struct_name);
	if (g_mangling_style == ManglingStyle::Itanium) {
		if (const TypeInfo* const owner = struct_name.isValid() ? findTypeByName(struct_name) : nullptr; owner != nullptr) {
			constructor_variant = normalizeItaniumConstructorVariant(*owner, constructor_variant);
		}
		std::string_view constructor_name = qualified_name;
		const size_t separator = qualified_name.rfind("::");
		if (separator != std::string_view::npos) {
			constructor_name = qualified_name.substr(separator + 2);
		}
		TypeSpecifierNode void_return(
			TypeCategory::Void,
			TypeQualifier::None,
			0,
			Token{},
			CVQualifier::None);
		return generateMangledName(
			constructor_name,
			void_return,
			param_types,
			false,
			struct_name,
			namespace_path,
			Linkage::CPlusPlus,
			false,
			false,
			constructor_variant);
	}
	return generateMSVCMangledNameForConstructor(qualified_name, param_types, namespace_path);
}

// Generate a constructor symbol from the canonical owning type name without
// requiring callers to split qualified names, own a declaration node, or
// select an ABI.
inline MangledName generateMangledNameForConstructor(
	StringHandle struct_name,
	std::span<const TypeSpecifierNode> param_types,
	std::span<const std::string_view> namespace_path,
	ConstructorVariant constructor_variant) {
	return generateMangledNameForConstructorForCurrentStyle(
		struct_name,
		param_types,
		namespace_path,
		constructor_variant);
}

inline MangledName generateMangledNameForConstructor(
	StringHandle struct_name,
	std::span<const ASTNode> param_nodes,
	std::span<const std::string_view> namespace_path,
	ConstructorVariant constructor_variant) {
	return generateMangledNameForConstructorForCurrentStyle(
		struct_name,
		param_nodes,
		namespace_path,
		constructor_variant);
}

inline bool usesMsvcMostDerivedConstructorFlag(const StructTypeInfo* record) {
	return g_mangling_style == ManglingStyle::MSVC && record != nullptr && !record->virtual_bases.empty();
}

inline std::optional<MangledName> tryGenerateCanonicalItaniumConstructorName(CanonicalTypeTable& table, TypeId owner_type,
	std::span<const ASTNode> params, ConstructorVariant variant) {
	itaniumAnonymousNamespaceComponentSignal() = false;
	FlashCpp::ManglingTelemetryScope telemetry_scope;
	StringBuilder builder;
	ItaniumManglingCtx context(builder);
	context += "_Z";
	const std::string_view marker = variant == ConstructorVariant::BaseObject ? "C2" : "C1";
	if (!tryAppendCanonicalItaniumSpecialMemberOwner(context, table, owner_type, marker)) {
		builder.reset();
		return std::nullopt;
	}
	if (params.empty()) {
		context += 'v';
	} else {
		for (const ASTNode& param : params) {
			appendItaniumTypeCode(context, param.as<DeclarationNode>().type_specifier_node(), true);
		}
	}
	return commitItaniumFunctionMangledName(builder, context);
}

// Use the same published owner and selected declaration for definitions and relocations.
// Constructor-template arguments are still a declaration-identity boundary, so
// those keep the existing compatibility spelling until boundary 6 publishes them.
// Class-template owners compose from their published TemplateDeclId and argument
// TypeIds on a shallow worklist; no class layout or deep argument chain is
// materialized here. Shapes without that published identity stay on the narrow
// compatibility path.
inline MangledName generateMangledNameForConstructor(const TypeInfo& owner, const ConstructorDeclarationNode* ctor, ConstructorVariant variant) {
	FlashCpp::ManglingTelemetryScope telemetry_scope;
	const std::span<const ASTNode> params = ctor == nullptr ? std::span<const ASTNode>{} : ctor->parameter_nodes();
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	if (g_mangling_style == ManglingStyle::Itanium) {
		variant = normalizeItaniumConstructorVariant(owner, variant);
		// The compatibility fallback still gets the declaration namespace, so a
		// nested class in an anonymous namespace keeps its enclosing components
		// and the `12_GLOBAL__N_1` spelling instead of a flattened owner.
		const NamespaceHandle owner_namespace = owner.namespaceHandle().isValid() ? owner.namespaceHandle() : owner.sourceNamespace();
		const auto fallback_name = [&]() {
			const ItaniumLegacyOwnerName legacy_owner = resolveItaniumLegacyOwnerName(owner.name(), owner_namespace);
			return generateMangledNameForConstructor(legacy_owner.owner, params, legacy_owner.namespace_path, variant);
		};
		if (owner.isTemplateInstantiation() && (ctor == nullptr || !ctor->has_template_parameters())) {
			if (const std::optional<TypeId> shallow_owner = tryImportShallowSpecializationIdentity(table, owner);
				shallow_owner.has_value()) {
				if (const std::optional<MangledName> canonical = tryGenerateCanonicalItaniumConstructorName(table, *shallow_owner, params, variant);
					canonical.has_value()) {
					return *canonical;
				}
			}
			return fallback_name();
		}
		const TypeId owner_type = tryImportCanonicalSpecialMemberOwner(table, owner);
		if (!owner_type || (ctor != nullptr && ctor->has_template_parameters())) {
			return fallback_name();
		}
		if (const std::optional<MangledName> canonical = tryGenerateCanonicalItaniumConstructorName(table, owner_type, params, variant);
			canonical.has_value()) {
			return *canonical;
		}
		return fallback_name();
	}
	const TypeId owner_type = tryImportCanonicalSpecialMemberOwner(table, owner);
	if (!owner_type || (ctor != nullptr && ctor->has_template_parameters())) {
		return generateMangledNameForConstructor(owner.name(), params, {}, variant);
	}
	const TypeInfo* const declaring_type = ctor == nullptr ? nullptr : tryGetTypeInfo(ctor->owning_type_index());
	const TypeInfo& mangling_owner = declaring_type != nullptr ? *declaring_type : owner;
	const TypeId mangling_owner_type = declaring_type != nullptr ? tryImportCanonicalSpecialMemberOwner(table, mangling_owner) : owner_type;
	if (!mangling_owner_type) {
		return generateMangledNameForConstructor(owner.name(), params, {}, variant);
	}
	const ConstructorDeclarationNode* const source = ctor == nullptr ? nullptr : ctor->template_specialization_source();
	const AccessSpecifier access = ctor != nullptr ? ctor->access() : AccessSpecifier::Public;
	StringBuilder builder;
	MsvcManglingCtx context(builder, table, true);
	bool appended;
	if (source != nullptr) {
		// The snapshot's innermost scope holds the constructor's own deduced
		// arguments. The canonical owner supplies any enclosing class arguments.
		const TemplateEnvironmentSnapshotNode* const snapshot = ctor->outer_template_environment_snapshot();
		appended = snapshot != nullptr && context.tryAppendConstructorTemplateHead(mangling_owner, access, source->template_parameters(), snapshot->bindings);
	} else {
		appended = context.tryAppendSpecialMemberHead("??0", mangling_owner_type, access, ReferenceQualifier::None, CVQualifier::None,
			CallingConvention::Default, MsvcMemberFunctionKind::NonVirtual);
	}
	if (!appended) {
		builder.reset();
		return generateMangledNameForConstructor(owner.name(), params, {}, variant);
	}
	builder.append('@');
	for (const auto& param : params) {
		context.appendSyntaxType(param.as<DeclarationNode>().type_specifier_node(), MsvcTypeUse::Parameter);
	}
	context.appendFunctionEnd(params.empty(), ctor != nullptr && ctor->is_variadic(), false);
	return MangledName(builder.commit());
}

// Generate MSVC mangled name for a destructor
// MSVC mangles destructors as ??1ClassName@Namespace@@... where 1 is the destructor marker
// This is called internally by generateMangledNameFromNode(DestructorDeclarationNode) when
// g_mangling_style == ManglingStyle::MSVC
inline MangledName generateMangledNameForDestructor(
	StringHandle struct_name,
	std::span<const std::string_view> namespace_path = {}) {
	FlashCpp::ManglingTelemetryScope telemetry_scope;
	StringBuilder builder;

	builder.append("??1");  // Destructor marker in MSVC mangling

	// Handle nested classes: "Outer::Inner" -> "Inner@Outer"
	// struct_name is a StringHandle, convert to view
	std::string_view remaining = StringTable::getStringView(struct_name);
	size_t sep_pos;
	while ((sep_pos = remaining.rfind("::")) != std::string_view::npos) {
		builder.append(remaining.substr(sep_pos + 2));
		builder.append('@');
		remaining = remaining.substr(0, sep_pos);
	}
	builder.append(remaining);  // Append the first (outermost) part

	// Add namespace path if present
	for (auto it = namespace_path.rbegin(); it != namespace_path.rend(); ++it) {
		builder.append('@');
		builder.append(*it);
	}

	// @@ = scope terminator, QEAA = __cdecl x64 calling convention (non-const),
	// @X = void parameters (no params), Z = end marker
	builder.append("@@QEAA@XZ");

	return MangledName(builder.commit());
}

inline bool hasCoffImplicitVirtualDestructor(const StructTypeInfo& record) {
	return record.has_vtable && !record.hasDestructor() && !record.isDestructorDeleted() && hasStructVirtualDestructor(&record);
}

// Classes without virtual bases share the destructor body between complete
// objects and base subobjects. With virtual bases MSVC emits a separate
// complete-object entry point (??_D) that destroys the shared bases after the
// base-subobject body (??1). The deleting entry points have a separate ABI.
inline MangledName generateMsvcDestructorBodyName(StringHandle owner_name, DestructorVariant variant) {
	const TypeInfo* const owner = findTypeByName(owner_name);
	const StructTypeInfo* const record = owner != nullptr ? owner->getStructInfo() : nullptr;
	const StructMemberFunction* const destructor = record != nullptr ? record->findDestructor() : nullptr;
	const bool deleting_variant = variant == DestructorVariant::ScalarDeleting || variant == DestructorVariant::VectorDeleting;
	const bool implicit_virtual = record != nullptr && destructor == nullptr && hasCoffImplicitVirtualDestructor(*record);
	if (record != nullptr && (destructor != nullptr || implicit_virtual || (!deleting_variant && !hasStructTrivialDestructor(record)))) {
		const bool complete_object_variant = variant == DestructorVariant::CompleteObject && !record->virtual_bases.empty();
		const bool declared_virtual = destructor != nullptr && (destructor->is_virtual || (!record->base_classes.empty() && hasStructVirtualDestructor(record)));
		const bool is_virtual = !complete_object_variant && (implicit_virtual || declared_virtual);
		const auto virtuality = is_virtual ? MsvcMemberFunctionKind::Virtual : MsvcMemberFunctionKind::NonVirtual;
		const auto access = destructor != nullptr ? destructor->access : AccessSpecifier::Public;
		StringBuilder builder;
		MsvcManglingCtx context(builder, requireFrontendContext().canonicalTypes(), true);
		const std::string_view code = variant == DestructorVariant::ScalarDeleting ? "??_G"
			: (variant == DestructorVariant::VectorDeleting ? "??_E" : (complete_object_variant ? "??_D" : "??1"));
		if (context.tryAppendSpecialMemberHead(code, *owner, access, ReferenceQualifier::None, CVQualifier::None,
			CallingConvention::Default, virtuality)) {
			if (deleting_variant) {
				builder.append("PEAXI@Z");
			} else {
				builder.append(complete_object_variant ? "XXZ" : "@XZ");
			}
			return MangledName(builder.commit());
		}
		builder.reset();
	}
	return generateMangledNameForDestructor(owner_name, {});
}

// MSVC names an adjusting destructor thunk as ??_E<owner>W<offset>EAA<signature>.
inline MangledName generateMsvcDeletingThunkName(StringHandle owner_name, int64_t offset) {
	FlashCpp::ManglingTelemetryScope telemetry_scope;
	const TypeInfo* const owner = findTypeByName(owner_name);
	const StructTypeInfo* const record = owner != nullptr ? owner->getStructInfo() : nullptr;
	const StructMemberFunction* const destructor = record != nullptr ? record->findDestructor() : nullptr;
	if (record != nullptr && (destructor != nullptr || hasCoffImplicitVirtualDestructor(*record))) {
		const auto access = destructor != nullptr ? destructor->access : AccessSpecifier::Public;
		StringBuilder builder;
		MsvcManglingCtx context(builder, requireFrontendContext().canonicalTypes(), true);
		if (context.tryAppendAdjustingThunkHead(MsvcAdjustingThunkKind::DeletingDestructor, {}, *owner, access, offset, ReferenceQualifier::None, CVQualifier::None,
			CallingConvention::Default)) {
			builder.append("PEAXI@Z");
			return MangledName(builder.commit());
		}
		builder.reset();
	}
	return {};
}

inline MangledName generateMsvcVirtualThunkName(const TypeInfo& owner, const StructMemberFunction& member, int64_t offset) {
	FlashCpp::ManglingTelemetryScope telemetry_scope;
	const auto& function = member.function_decl.as<FunctionDeclarationNode>();
	StringBuilder builder;
	MsvcManglingCtx context(builder, requireFrontendContext().canonicalTypes(), true);
	const auto kind = isAssignOperator(member.operator_kind) ? MsvcAdjustingThunkKind::Assignment : MsvcAdjustingThunkKind::NamedMember;
	if (!context.tryAppendAdjustingThunkHead(kind, member.getName().view(), owner, member.access, offset, member.ref_qualifier,
		member.cv_qualifier, function.calling_convention())) {
		builder.reset();
		return {};
	}
	context.appendSyntaxType(function.decl_node().type_specifier_node(), MsvcTypeUse::Result);
	for (const ASTNode& parameter : function.parameter_nodes()) {
		context.appendSyntaxType(parameter.as<DeclarationNode>().type_specifier_node(), MsvcTypeUse::Parameter);
	}
	context.appendFunctionEnd(function.parameter_nodes().empty(), function.is_variadic(), false);
	return MangledName(builder.commit());
}

// Encode one Itanium destructor name for a published owner. The complete and
// base bodies are D1 and D2; a translation-unit-local owner without virtual
// bases publishes only the base-object body, matching clang. The owner chain
// comes from the published class identity when it is available, so an anonymous
// namespace and a template argument list are encoded from that identity rather
// than from an instantiated spelling. A destructor has no parameters.
inline MangledName generateItaniumDestructorName(StringHandle owner_name, DestructorVariant variant, std::span<const std::string_view> namespace_path) {
	itaniumAnonymousNamespaceComponentSignal() = false;
	FlashCpp::ManglingTelemetryScope telemetry_scope;
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	const TypeInfo* const owner = findTypeByName(owner_name);
	std::optional<TypeId> owner_type;
	if (owner != nullptr) {
		variant = normalizeItaniumDestructorVariant(*owner, variant);
		owner_type = tryImportCanonicalItaniumMemberOwner(table, *owner);
		if (owner_type.has_value()) {
			StringBuilder builder;
			ItaniumManglingCtx ctx(builder);
			ctx.setNamespacePath(namespace_path);
			ctx += "_Z";
			const std::string_view marker = variant == DestructorVariant::BaseObject ? "D2" : "D1";
			if (tryAppendCanonicalItaniumSpecialMemberOwner(ctx, table, *owner_type, marker)) {
				ctx += 'v';
				return commitItaniumFunctionMangledName(builder, ctx);
			}
			builder.reset();
		}
	}
	const std::string_view owner_view = StringTable::getStringView(owner_name);
	const size_t separator = owner_view.rfind("::");
	const std::string_view dtor_name = StringBuilder().append("~"sv).append(
		separator == std::string_view::npos ? owner_view : owner_view.substr(separator + 2)).commit();
	TypeSpecifierNode return_type(TypeCategory::Void, TypeQualifier::None, 0, Token{}, CVQualifier::None);
	const std::span<const TypeSpecifierNode> params;
	// A rejected chain can be a nested class whose canonical row flattened the
	// enclosing class. Recover the declaration namespace and hand the legacy
	// encoder the owner spelling with that namespace split off, so the enclosing
	// class components are never dropped and an anonymous namespace contributes
	// `12_GLOBAL__N_1`. The canonical row is preferred because the flat name
	// lookup can miss the row that carries the namespace.
	StringHandle fallback_owner_name = owner_name;
	std::vector<std::string_view> fallback_namespace_path;
	std::span<const std::string_view> fallback_path = namespace_path;
	if (namespace_path.empty()) {
		const TypeInfo* published_owner = owner;
		if (owner_type.has_value()) {
			if (const TypeInfo* const canonical_row = tryFindPublishedCanonicalClassTypeInfo(table, *owner_type); canonical_row != nullptr) {
				published_owner = canonical_row;
			}
		}
		if (published_owner != nullptr) {
			const NamespaceHandle owner_ns = published_owner->sourceNamespace().isValid()
				? published_owner->sourceNamespace() : published_owner->namespaceHandle();
			ItaniumLegacyOwnerName resolved = resolveItaniumLegacyOwnerName(owner_name, owner_ns);
			fallback_owner_name = resolved.owner;
			fallback_namespace_path = std::move(resolved.namespace_path);
			fallback_path = fallback_namespace_path;
		}
	}
	StringBuilder builder;
	ItaniumManglingCtx ctx(builder);
	ctx.setNamespacePath(fallback_path);
	if (fallback_owner_name.isValid() || !fallback_path.empty()) {
		populateSubstitutionsFromClassContext(ctx, fallback_owner_name, fallback_path);
	}
	const std::string_view marker = variant == DestructorVariant::BaseObject ? "D2" : "D1";
	generateItaniumMangledName(ctx, dtor_name, return_type, params, false, fallback_owner_name, fallback_path, false,
		ReferenceQualifier::None, ConstructorVariant::Complete, marker);
	const MangledName name = commitItaniumFunctionMangledName(builder, ctx);
	// A flattened nested-class fallback can lose its `12_GLOBAL__N_1` component;
	// the owner's declaration namespace still proves the entity is local, so keep
	// two translation units' definitions from merging.
	if (owner != nullptr && isTranslationUnitLocalClassOwner(*owner)) {
		registerTranslationUnitLocalMangledName(name.view());
	}
	return name;
}

// The declaration node, the implicit-destructor emitter and the standalone
// node entry all encode the same function, so they share the owner-keyed core.
inline MangledName generateItaniumDestructorVariantName(const DestructorDeclarationNode& dtor_node, DestructorVariant variant,
	std::span<const std::string_view> namespace_path) {
	return generateItaniumDestructorName(dtor_node.struct_name(), variant, namespace_path);
}

// Implicit destructors have no AST node and no declaration namespace path, so
// they pass the owner spelling alone. The COFF path keeps its own encoder.
inline MangledName generateImplicitDestructorName(StringHandle owner, DestructorVariant variant) {
	if (g_mangling_style == ManglingStyle::Itanium) {
		return generateItaniumDestructorName(owner, variant, {});
	}
	return generateMsvcDestructorBodyName(owner, variant);
}

inline MangledName generateDestructorVariantName(
	const DestructorDeclarationNode& dtor_node, DestructorVariant variant, std::span<const std::string_view> namespace_path) {
	if (g_mangling_style == ManglingStyle::Itanium) {
		return generateItaniumDestructorVariantName(dtor_node, variant, namespace_path);
	}
	return generateMsvcDestructorBodyName(dtor_node.struct_name(), variant);
}

inline MangledName generateDestructorVariantName(const DestructorDeclarationNode& dtor_node, DestructorVariant variant) {
	return generateDestructorVariantName(dtor_node, variant, {});
}

// Generate mangled name from a ConstructorDeclarationNode
inline MangledName generateMangledNameFromNode(
	const ConstructorDeclarationNode& ctor_node,
	std::span<const std::string_view> namespace_path,
	ConstructorVariant constructor_variant) {
	FlashCpp::ManglingTelemetryScope telemetry_scope;
	if (g_mangling_style == ManglingStyle::Itanium && !ctor_node.has_template_parameters()) {
		const TypeInfo* const owner = tryGetTypeInfo(ctor_node.owning_type_index());
		if (owner != nullptr) {
			return generateMangledNameForConstructor(*owner, &ctor_node, constructor_variant);
		}
	}
	return generateMangledNameForConstructor(ctor_node.struct_name(), ctor_node.parameter_nodes(), namespace_path, constructor_variant);
}

// Generate mangled name from a DestructorDeclarationNode
inline MangledName generateMangledNameFromNode(
	const DestructorDeclarationNode& dtor_node,
	std::span<const std::string_view> namespace_path = {}) {
	FlashCpp::ManglingTelemetryScope telemetry_scope;
	// Check mangling style and use appropriate mangler
	if (g_mangling_style == ManglingStyle::Itanium) {
		// The standalone node entry has always produced the complete-object D1
		// spelling, which is exactly what the shared owner-keyed core emits for
		// CompleteObject with an empty parameter list.
		return generateItaniumDestructorName(dtor_node.struct_name(), DestructorVariant::CompleteObject, namespace_path);
	}
	return generateMangledNameForDestructor(dtor_node.struct_name(), namespace_path);
}

} // namespace NameMangling
