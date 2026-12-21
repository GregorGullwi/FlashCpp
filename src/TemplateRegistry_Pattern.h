#pragma once
#include "CanonicalTypeAdapter.h"
#include "TemplateEnvironment.h"
#include "CanonicalTypeAdapter.h"
#include "TemplateRegistry_Types.h"
#include "TemplatePackExpansion.h"

#include <deque>
#include <limits>
#include <new>
#include <span>
#include <unordered_set>

// Parser-side scope for partial-specialization pattern arguments only. It is a
// materialization bridge, not canonical identity: it keeps a dependent alias-id
// on the pattern syntax so the importer can key it by declaration, while
// ordinary template bodies still substitute aliases to their targets.
inline thread_local bool gPartialPatternAliasScope = false;
inline bool inPartialPatternAliasScope() { return gPartialPatternAliasScope; }

struct ScopedPartialPatternAliasIdentity {
	bool saved;

	ScopedPartialPatternAliasIdentity() : saved(gPartialPatternAliasScope) { gPartialPatternAliasScope = true; }
	~ScopedPartialPatternAliasIdentity() { gPartialPatternAliasScope = saved; }
};

// An alias-template-id whose declaration cannot be substituted into one type
// specifier keeps its own canonical identity: the alias TemplateDeclId plus the
// ordered use-site argument links. A variadic alias parameter list, a use whose
// arity does not match the declaration, and a target that is still a dependent
// member type are exactly the shapes the legacy alias expander cannot rewrite.
// Keeping the alias specialization (rather than its lossy projected type index)
// lets the canonical importer key the pattern without a spelling.
inline bool partialPatternAliasKeepsDeclarationIdentity(FrontendContext& context, const ASTNode& argument) {
	if (!argument.is<TypeSpecifierNode>()) {
		return false;
	}
	const TypeSpecifierNode& syntax = argument.as<TypeSpecifierNode>();
	if (!syntax.is_alias_template_specialization() || !syntax.specialization_template_decl()) {
		return false;
	}
	const std::optional<ASTNode> published = context.templateDecls().primaryAliasPattern(syntax.specialization_template_decl());
	if (!published.has_value() || !published->is<TemplateAliasNode>()) {
		return false;
	}
	const TemplateAliasNode& alias = published->as<TemplateAliasNode>();
	if (alias.template_parameters().size() != syntax.specialization_arg_count()) {
		return true;
	}
	for (const TemplateParameterNode& parameter : alias.template_parameters()) {
		if (parameter.is_variadic()) {
			return true;
		}
	}
	const TypeSpecifierNode& target = alias.target_type_node();
	return target.has_dependent_name_type() || target.category() == TypeCategory::Invalid;
}

template <typename AliasExpander>
inline size_t expandPartialPatternAliasArgumentsWithCanonicalIdentity(FrontendContext& context,
	TemplateArgumentVector& arguments, std::vector<ASTNode>& argument_syntax, AliasExpander expand_aliases) {
	const size_t count = std::min(arguments.size(), argument_syntax.size());
	std::vector<std::optional<ASTNode>> kept_syntax;
	std::vector<std::optional<TemplateTypeArg>> kept_arguments;
	kept_syntax.reserve(count);
	kept_arguments.reserve(count);
	for (size_t index = 0; index < count; ++index) {
		if (partialPatternAliasKeepsDeclarationIdentity(context, argument_syntax[index])) {
			kept_syntax.push_back(argument_syntax[index]);
			kept_arguments.push_back(arguments[index]);
		} else {
			kept_syntax.push_back(std::nullopt);
			kept_arguments.push_back(std::nullopt);
		}
	}
	const size_t expanded = expand_aliases(arguments, argument_syntax);
	for (size_t index = 0; index < count; ++index) {
		if (!kept_syntax[index].has_value()) {
			continue;
		}
		argument_syntax[index] = *kept_syntax[index];
		arguments[index] = *kept_arguments[index];
	}
	return expanded;
}

struct ExtendedPartialPatternScratchRollback {
	MonotonicScratchArena& arena;
	ScratchArenaState mark;

	~ExtendedPartialPatternScratchRollback() { arena.rollbackTo(mark); }
};

// 3A canonical partial-pattern import for shapes whose flat spelling cannot be
// normalized by the legacy importer. A member-pointer callable or an ordered
// declarator with a function, array, reference, or member-pointer component owns
// its canonical identity through the published declaration and the imported
// signature/owner nodes, not through the synthesized `$pattern` spelling. An
// alias-template-id that could not be expanded keeps its own declaration identity
// and ordered argument links, which is still canonical and order-independent.
// A named concept or requires-clause body that cannot be normalized stays
// fail-closed: this importer never guesses an identity from a spelling.
inline bool extendedPartialPatternIsBareFunction(const TypeSpecifierNode& syntax) {
	if (!syntax.has_function_signature() || syntax.has_ordered_declarator() || syntax.has_member_class()) {
		return false;
	}
	if (syntax.reference_qualifier() != ReferenceQualifier::None || syntax.is_array() || syntax.has_pointee_array_declarator() ||
		syntax.has_unsized_outer_array_dimension()) {
		return false;
	}
	return syntax.category() != TypeCategory::FunctionPointer && syntax.category() != TypeCategory::MemberFunctionPointer &&
		syntax.category() != TypeCategory::MemberObjectPointer;
}

inline bool extendedPartialPatternIsPointerCallable(const TypeSpecifierNode& syntax) {
	if (!syntax.has_function_signature() || syntax.has_member_class()) {
		return false;
	}
	if (syntax.has_ordered_declarator()) {
		bool pointer_only = true;
		for (const DeclaratorComponent& component : syntax.declarator_components()) {
			pointer_only &= component.kind == DeclaratorComponentKind::Pointer;
		}
		if (!pointer_only) {
			return false;
		}
	}
	if (extendedPartialPatternIsBareFunction(syntax)) {
		return false;
	}
	return syntax.category() != TypeCategory::MemberFunctionPointer && syntax.category() != TypeCategory::MemberObjectPointer;
}

inline bool extendedPartialPatternNoexceptIsSupported(const FunctionSignature& signature) {
	if (!signature.noexcept_expression.has_value()) {
		return !static_cast<bool>(signature.dependent_noexcept);
	}
	return static_cast<bool>(signature.dependent_noexcept) && !signature.is_noexcept;
}

inline TypeId extendedPartialPatternCallable(CanonicalTypeTable& table, const FunctionSignature& signature, TypeId return_type,
	std::span<CanonicalTemplateArgument> parameters) {
	std::vector<TypeId> adjusted_parameters;
	adjusted_parameters.reserve(parameters.size());
	for (CanonicalTemplateArgument& argument : parameters) {
		TypeId parameter = table.withoutTopLevelQualifiers(argument.type);
		const CanonicalTypeNode parameter_node = table.node(parameter);
		if (parameter_node.kind == CanonicalTypeKind::Array) {
			parameter = table.pointer(parameter_node.child);
		} else if (parameter_node.kind == CanonicalTypeKind::Function) {
			parameter = table.pointer(parameter);
		}
		argument.type = parameter;
		adjusted_parameters.push_back(parameter);
	}
	return table.function(return_type, adjusted_parameters, signature.is_variadic, functionSignatureCV(signature),
		signature.function_reference_qualifier, signature.is_noexcept, toCanonicalCallingConvention(signature.calling_convention),
		toCanonicalDllLinkage(signature.linkage), signature.dependent_noexcept);
}

// Rebind a pattern parameter spelling or flat registration onto the primary's
// canonical slot so the shared canonical importer can compose nested signatures
// and member-pointer owners. The copies are local; only published canonical
// nodes survive the caller's transaction.
inline void stampExtendedPartialFunctionSignature(FunctionSignature& signature, TemplateDeclId primary,
	std::span<const TemplateParameterNode> parameters, std::vector<FunctionSignature*>& pending,
	std::unordered_set<FunctionSignature*>& visited) {
	const auto stamp_function_type = [&](FunctionType& type) {
		for (uint32_t index = 0; index < parameters.size(); ++index) {
			const TemplateParameterNode& parameter = parameters[index];
			if (parameter.kind() != TemplateParameterKind::Type) {
				continue;
			}
			const bool name_match = type.template_parameter_name.isValid() && type.template_parameter_name == parameter.nameHandle();
			const bool index_match = type.type_index.is_valid() && type.type_index == parameter.registered_type_index();
			if (!name_match && !index_match) {
				continue;
			}
			type.template_parameter_name = parameter.nameHandle();
			type.template_parameter_decl = primary;
			type.template_parameter_index = index;
			break;
		}
		if (type.callable_signature != nullptr && visited.insert(type.callable_signature).second) {
			FunctionSignature* nested = allocatePersistentFunctionSignature(*type.callable_signature);
			type.callable_signature = nested;
			pending.push_back(nested);
		}
	};
	signature.updateReturnType(stamp_function_type);
	signature.updateParameterTypes([&](OverloadVector<FunctionType, 4>& types) {
		for (FunctionType& type : types) {
			stamp_function_type(type);
		}
	});
}

inline void stampExtendedPartialPatternParameters(TypeSpecifierNode& syntax, TemplateDeclId primary,
	std::span<const TemplateParameterNode> parameters, std::vector<FunctionSignature*>& pending,
	std::unordered_set<FunctionSignature*>& visited) {
	// Source-level nesting can be deeper than the native stack allows, so the
	// walk is iterative; signature nesting uses the same arena-owned worklist.
	std::vector<TypeSpecifierNode*> pending_syntax{&syntax};
	while (!pending_syntax.empty()) {
		TypeSpecifierNode& current = *pending_syntax.back();
		pending_syntax.pop_back();
		for (uint32_t index = 0; index < parameters.size(); ++index) {
			const TemplateParameterNode& parameter = parameters[index];
			if (parameter.kind() != TemplateParameterKind::Type) {
				continue;
			}
			const bool name_match = current.has_template_parameter_identity() && current.template_parameter_name() == parameter.nameHandle();
			const bool index_match = current.type_index().is_valid() && current.type_index() == parameter.registered_type_index();
			if (!name_match && !index_match) {
				continue;
			}
			current.set_template_parameter_identity(parameter.nameHandle());
			current.set_template_parameter_decl(primary, index);
			break;
		}
		if (current.has_function_signature()) {
			FunctionSignature signature = current.function_signature();
			stampExtendedPartialFunctionSignature(signature, primary, parameters, pending, visited);
			current.set_function_signature(signature);
		}
		if (current.has_template_specialization()) {
			for (size_t index = 0; index < current.specialization_arg_count(); ++index) {
				if (current.specialization_arg_is_type(index)) {
					pending_syntax.push_back(&current.specialization_arg_type(index));
				}
			}
		}
	}
}

inline std::optional<TypeId> tryImportExtendedPartialTypePattern(CanonicalTypeTable& table, MonotonicScratchArena& scratch,
	TemplateDeclId primary, std::span<const TemplateParameterNode> parameters, const TypeSpecifierNode& root, bool root_dependent) {
	struct Frame {
		const TypeSpecifierNode* syntax;
		Frame* parent;
		size_t next_argument;
		CanonicalTemplateArgument* arguments() { return reinterpret_cast<CanonicalTemplateArgument*>(this + 1); }
	};
	static_assert(sizeof(Frame) == 24);
	static_assert(std::is_trivially_destructible_v<Frame> && std::is_trivially_destructible_v<CanonicalTemplateArgument>);
	const ScratchArenaState scratch_mark = scratch.mark();
	ExtendedPartialPatternScratchRollback scratch_scope{scratch, scratch_mark};
	const auto child_count = [](const TypeSpecifierNode& syntax) -> size_t {
		if (extendedPartialPatternIsBareFunction(syntax) || extendedPartialPatternIsPointerCallable(syntax)) {
			return syntax.function_signature().parameter_types().size() + 1;
		}
		return syntax.has_template_specialization() ? syntax.specialization_arg_count() : 0;
	};
	const auto make_frame = [&scratch, &child_count](const TypeSpecifierNode& syntax, Frame* parent) {
		const size_t count = child_count(syntax);
		if (count > (std::numeric_limits<size_t>::max() - sizeof(Frame)) / sizeof(CanonicalTemplateArgument)) {
			throw InternalError("extended partial pattern argument storage overflow");
		}
		void* storage = scratch.allocate(sizeof(Frame) + count * sizeof(CanonicalTemplateArgument), alignof(Frame));
		Frame* frame = new (storage) Frame{&syntax, parent, 0};
		if (count != 0) new (frame->arguments()) CanonicalTemplateArgument[count]{};
		return frame;
	};
	// Function signatures use arena-owned storage, so a stamped copy never holds
	// a pointer into a stack frame that is about to be reclaimed.
	std::vector<FunctionSignature*> stamped_signatures;
	std::unordered_set<FunctionSignature*> visited_signatures;
	const auto import_complete_shape = [&](const TypeSpecifierNode& syntax, bool conversion_from_root) -> std::optional<TypeId> {
		const bool stamped_shape = syntax.has_function_signature() || syntax.has_ordered_declarator() || syntax.has_member_class() ||
			syntax.category() == TypeCategory::MemberFunctionPointer || syntax.category() == TypeCategory::MemberObjectPointer;
		if ((conversion_from_root && root_dependent && !stamped_shape) ||
			(!stamped_shape && (syntax.has_template_parameter_identity() || syntax.has_template_parameter_decl()))) {
			return std::nullopt;
		}
		TypeSpecifierNode bound = syntax;
		tryBindPublishedTypeEntity(bound);
		stampExtendedPartialPatternParameters(bound, primary, parameters, stamped_signatures, visited_signatures);
		for (size_t index = 0; index < stamped_signatures.size(); ++index) {
			stampExtendedPartialFunctionSignature(*stamped_signatures[index], primary, parameters, stamped_signatures, visited_signatures);
		}
		return tryImportSupportedCanonical(table, bound);
	};
	const auto import_base = [&](const TypeSpecifierNode& syntax, bool conversion_from_root) -> std::optional<TypeId> {
		for (size_t index = 0; index < parameters.size(); ++index) {
			const TypeIndex parameter = parameters[index].registered_type_index();
			if (!syntax.has_function_signature() && parameter.is_valid() && parameter == syntax.type_index() &&
				parameter.category() == syntax.type_index().category()) {
				const TypeId base = table.templateParameter(primary, static_cast<uint32_t>(index));
				const CanonicalTypeImport shaped = importCanonicalShapedBase(table, syntax, CanonicalTypeImportContext::Exact, base);
				if (shaped.status != CanonicalTypeImportStatus::Supported) return std::nullopt;
				return shaped.type;
			}
		}
		// A callable or member-pointer specifier already composes its complete
		// canonical shape from signatures and owner nodes. Unwrapping to a flat
		// builtin would discard that signature, so keep the imported result.
		if (syntax.has_function_signature() || syntax.has_ordered_declarator() || syntax.has_member_class() ||
			syntax.category() == TypeCategory::MemberFunctionPointer || syntax.category() == TypeCategory::MemberObjectPointer) {
			return import_complete_shape(syntax, conversion_from_root);
		}
		std::optional<TypeId> result = import_complete_shape(syntax, conversion_from_root);
		if (!result.has_value()) return std::nullopt;
		TypeId base = *result;
		while (true) {
			const CanonicalTypeNode node = table.node(base);
			if (node.kind == CanonicalTypeKind::Qualified || node.kind == CanonicalTypeKind::Pointer || node.kind == CanonicalTypeKind::LValueReference ||
				node.kind == CanonicalTypeKind::RValueReference || node.kind == CanonicalTypeKind::Array) {
				base = node.child;
				continue;
			}
			if (node.kind != CanonicalTypeKind::Builtin && node.kind != CanonicalTypeKind::Record && node.kind != CanonicalTypeKind::Enum) {
				return std::nullopt;
			}
			break;
		}
		return base;
	};
	std::deque<TypeSpecifierNode> function_parameters;
	Frame* pending = make_frame(root, nullptr);
	while (pending != nullptr) {
		Frame& frame = *pending;
		const TypeSpecifierNode& syntax = *frame.syntax;
		if (syntax.is_pack_expansion() || syntax.has_concept_constraint() || syntax.has_dependent_name_type()) {
			return std::nullopt;
		}
		if (syntax.has_member_class() && !syntax.has_member_class_type_id() && !syntax.has_member_class_entity()) {
			return std::nullopt;
		}
		for (const DeclaratorComponent& component : syntax.declarator_components()) {
			if (component.kind == DeclaratorComponentKind::Function || component.kind == DeclaratorComponentKind::MemberFunctionPointer) {
				if (!syntax.has_function_signature() || !syntax.function_signature().hasStructuredTypes() ||
					syntax.function_signature().class_name.isValid() || !extendedPartialPatternNoexceptIsSupported(syntax.function_signature())) {
					return std::nullopt;
				}
			} else if (component.kind == DeclaratorComponentKind::MemberObjectPointer && !component.hasMemberOwner()) {
				return std::nullopt;
			}
		}
		const bool bare_function = extendedPartialPatternIsBareFunction(syntax);
		const bool callable = extendedPartialPatternIsPointerCallable(syntax);
		if ((bare_function || callable) && !syntax.function_signature().hasStructuredTypes()) return std::nullopt;
		const size_t count = child_count(syntax);
		std::optional<TypeId> result;
		if (syntax.has_template_specialization() && !bare_function && !callable) {
			if (frame.next_argument < count) {
				const size_t index = frame.next_argument++;
				if (syntax.specialization_arg_is_value(index)) {
					frame.arguments()[index] = CanonicalTemplateArgument::makeValue(syntax.specialization_arg_value(index));
					continue;
				}
				if (!syntax.specialization_arg_is_type(index)) return std::nullopt;
				pending = make_frame(syntax.specialization_arg_type(index), &frame);
				continue;
			}
			const TypeId base = syntax.is_alias_template_specialization()
				? table.aliasTemplateSpecialization(syntax.specialization_template_decl(),
					std::span<const CanonicalTemplateArgument>(frame.arguments(), count))
				: table.templateSpecialization(syntax.specialization_template_decl(),
					std::span<const CanonicalTemplateArgument>(frame.arguments(), count));
			const CanonicalTypeImport shaped = importCanonicalShapedBase(table, syntax, CanonicalTypeImportContext::Exact, base);
			if (shaped.status != CanonicalTypeImportStatus::Supported) return std::nullopt;
			result = shaped.type;
		} else if (bare_function || callable) {
			const FunctionSignature& signature = syntax.function_signature();
			if (signature.class_name.isValid() || !extendedPartialPatternNoexceptIsSupported(signature)) {
				return std::nullopt;
			}
			if (frame.next_argument < count) {
				const size_t index = frame.next_argument++;
				if (index == 0) {
					function_parameters.push_back(typeSpecifierFromFunctionType(signature.return_type()));
				} else {
					const FunctionType& parameter = signature.parameter_types()[index - 1];
					TypeSpecifierNode parameter_syntax = typeSpecifierFromFunctionType(parameter);
					if (parameter.is_pack_expansion) {
						parameter_syntax.set_pack_expansion(false);
					}
					function_parameters.push_back(std::move(parameter_syntax));
				}
				pending = make_frame(function_parameters.back(), &frame);
				continue;
			}
			const TypeId return_type = frame.arguments()[0].type;
			const TypeId function = extendedPartialPatternCallable(table, signature, return_type,
				std::span<CanonicalTemplateArgument>(frame.arguments() + 1, count - 1));
			result = bare_function ? function : shapeCanonicalCallableType(table, function, syntax, CanonicalTypeImportContext::Exact);
		} else {
			result = import_base(syntax, frame.syntax == &root);
			if (!result.has_value()) return std::nullopt;
		}
		pending = frame.parent;
		if (pending == nullptr) {
			return result;
		}
		pending->arguments()[pending->next_argument - 1] = CanonicalTemplateArgument::makeType(*result);
	}
	throw InternalError("extended partial pattern normalization ended without a result");
}

struct CanonicalPartialPatternExtendedOptions {
	bool allow_concept_constrained_parameters;
	bool allow_non_type_literal_arguments;
	bool allow_pack_parameters;
};

inline constexpr CanonicalPartialPatternExtendedOptions kCanonicalPartialPatternExtendedComplete{
	.allow_concept_constrained_parameters = true,
	.allow_non_type_literal_arguments = true,
	.allow_pack_parameters = true,
};

template <typename LegacyImporter>
inline std::optional<TypeId> tryImportExtendedCanonicalPartialClassPattern(FrontendContext& context, TemplateDeclId primary,
	std::span<const TemplateParameterNode> parameters, std::span<const TemplateTypeArg> arguments,
	std::span<const ASTNode> argument_syntax, CanonicalPartialPatternExtendedOptions options, LegacyImporter legacy_import) {
	const std::optional<TypeId> legacy = legacy_import(parameters, arguments, argument_syntax);
	if (legacy.has_value()) {
		return legacy;
	}
	if (!primary || parameters.empty() || arguments.empty() || (!argument_syntax.empty() && argument_syntax.size() != arguments.size())) {
		return std::nullopt;
	}
	for (const TemplateParameterNode& parameter : parameters) {
		if (parameter.kind() != TemplateParameterKind::Type ||
			(parameter.is_variadic() && !options.allow_pack_parameters) ||
			(parameter.has_concept_constraint() && !options.allow_concept_constrained_parameters)) return std::nullopt;
	}
	CanonicalTypeTable& table = context.canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	MonotonicScratchArena& scratch = context.scratchArena();
	const ScratchArenaState scratch_mark = scratch.mark();
	ExtendedPartialPatternScratchRollback scratch_scope{scratch, scratch_mark};
	if (arguments.size() > std::numeric_limits<size_t>::max() / sizeof(CanonicalTemplateArgument)) {
		throw InternalError("extended partial pattern argument count overflow");
	}
	void* argument_storage = scratch.allocate(arguments.size() * sizeof(CanonicalTemplateArgument), alignof(CanonicalTemplateArgument));
	CanonicalTemplateArgument* pattern_arguments = new (argument_storage) CanonicalTemplateArgument[arguments.size()]{};
	for (size_t index = 0; index < arguments.size(); ++index) {
		const TemplateTypeArg& argument = arguments[index];
		if (argument.member_pointer_kind != MemberPointerKind::None) return std::nullopt;
		if (argument.is_pack) {
			if (!options.allow_pack_parameters || !argument.isTypeArgument() || !argument.dependent_name.isValid()) return std::nullopt;
			size_t parameter_index = parameters.size();
			for (size_t candidate = 0; candidate < parameters.size(); ++candidate) {
				if (parameters[candidate].nameHandle() == argument.dependent_name) {
					parameter_index = candidate;
					break;
				}
			}
			if (parameter_index == parameters.size() || !parameters[parameter_index].is_variadic()) return std::nullopt;
			pattern_arguments[index] = CanonicalTemplateArgument::makeType(table.templateParameter(primary, static_cast<uint32_t>(parameter_index)));
			continue;
		}
		if (!argument.isTypeArgument()) {
			if (!options.allow_non_type_literal_arguments || !argument.is_value || argument.is_dependent ||
				argument.is_template_template_arg) return std::nullopt;
			const std::optional<TypeId> value = tryImportCanonicalValue(table, argument.valueIdentity());
			if (!value.has_value()) return std::nullopt;
			pattern_arguments[index] = CanonicalTemplateArgument::makeValue(*value);
			continue;
		}
		std::optional<TypeId> imported;
		if (argument_syntax.empty()) {
			const TypeSpecifierNode syntax = typeSpecifierFromTemplateTypeArgProjection(argument);
			imported = tryImportExtendedPartialTypePattern(table, scratch, primary, parameters, syntax, argument.is_dependent);
		} else {
			if (!argument_syntax[index].is<TypeSpecifierNode>()) return std::nullopt;
			imported = tryImportExtendedPartialTypePattern(table, scratch, primary, parameters, argument_syntax[index].as<TypeSpecifierNode>(),
				argument.is_dependent);
		}
		if (!imported.has_value() || !table.dependsOnlyOnTemplateParameters(*imported, primary)) return std::nullopt;
		pattern_arguments[index] = CanonicalTemplateArgument::makeType(*imported);
	}
	const TypeId pattern = table.templateSpecialization(primary, std::span<const CanonicalTemplateArgument>(pattern_arguments, arguments.size()));
	transaction.commit();
	return pattern;
}

inline bool patternPointerDepthMatches(
	const TemplateTypeArg& pattern_arg,
	const TemplateTypeArg& concrete_arg,
	bool pattern_arg_is_deduced_type_param) {
	if (pattern_arg_is_deduced_type_param) {
		return pattern_arg.pointer_depth <= concrete_arg.pointer_depth;
	}
	return pattern_arg.pointer_depth == concrete_arg.pointer_depth;
}

// Resolve the published declaration identity of a member-pointer owner. The
// ordered declarator carries the owner entity on the pattern side; a concrete
// projection keeps the owner name, which the type registry resolves to the
// same declaration. An unresolved name yields no identity, so no owner is
// invented from a spelling.
inline std::optional<EntityId> tryResolveMemberPointerOwnerEntity(const TemplateTypeArg& argument) {
	for (const DeclaratorComponent& component : argument.ordered_declarator) {
		if (component.kind != DeclaratorComponentKind::MemberObjectPointer && component.kind != DeclaratorComponentKind::MemberFunctionPointer) {
			continue;
		}
		if (component.owner_identity_kind == DeclaratorOwnerIdentityKind::Entity) {
			const EntityId entity = component.memberOwnerEntity();
			if (entity) {
				return entity;
			}
		}
		break;
	}
	if (!argument.member_class_name.isValid()) {
		return std::nullopt;
	}
	auto type_it = getTypesByNameMap().find(argument.member_class_name);
	if (type_it == getTypesByNameMap().end() || type_it->second == nullptr) {
		return std::nullopt;
	}
	const StructTypeInfo* struct_info = type_it->second->getStructInfo();
	if (struct_info == nullptr || struct_info->declaration_node == nullptr || !struct_info->declaration_node->has_entity_id()) {
		return std::nullopt;
	}
	const EntityId entity = struct_info->declaration_node->entity_id();
	return entity ? std::optional<EntityId>(entity) : std::nullopt;
}

// Facts the out-of-line declarator scanner produces about a definition, packed
// into one byte. = default / = delete is not duplicated here: that is general
// function state owned by the function declaration, not an out-of-line fact.
enum class OutOfLineMemberFunctionFlags : uint8_t {
	None = 0,
	// The definition has a constructor member-initializer list before its body,
	// so replay must start at ':' rather than '{'.
	HasInitializerList = 1 << 0,
	// The out-of-line definition's inner template head belongs to an
	// intervening member class template rather than to the function itself, e.g.
	//   template<typename T> template<typename U> int Owner<T>::Box<U>::value();
	// inner_template_params are then the member class's parameters, so the
	// member may be a plain function and must not be matched as a function
	// template by the inner parameter count.
	InnerParamsBelongToMemberClass = 1 << 1,
	// The function has a third head after its two enclosing class heads, e.g.
	//   template<typename T> template<typename U> template<typename V>
	//   V Owner<T>::Box<U>::convert(V v);
	FunctionHasOwnTemplateHead = 1 << 2,
	// The out-of-line definition is '= default'. Instantiation materializes the
	// corresponding member as an explicitly-defaulted (empty-body) function
	// instead of replaying a body.
	IsDefaulted = 1 << 3,
	// Both signatures publish identical canonical types after rebinding a
	// renamed enclosing class head. Replay can use the resulting declaration ID.
	HasCanonicalRenamedClassSignature = 1 << 4,
	// Canonical signature types and equivalent constraints identify the
	// declaration for a two-head member template. Replay also checks its signature.
	HasCanonicalConstrainedSignature = 1 << 5,
	// Both a template-head and a trailing requires-clause were present and
	// were merged into the definition's single constraint formula.
	HasMergedRequiresClauses = 1 << 6,
};

inline OutOfLineMemberFunctionFlags operator|(OutOfLineMemberFunctionFlags a,
	OutOfLineMemberFunctionFlags b) {
	return static_cast<OutOfLineMemberFunctionFlags>(
		static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}

inline OutOfLineMemberFunctionFlags& operator|=(OutOfLineMemberFunctionFlags& a,
	OutOfLineMemberFunctionFlags b) {
	return a = a | b;
}

inline bool hasOutOfLineMemberFunctionFlag(OutOfLineMemberFunctionFlags flags,
	OutOfLineMemberFunctionFlags bit) {
	return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(bit)) != 0;
}

// Sets `bit` when `enabled` is true without branching: the boolean multiplies
// the bit value, so the mask is either 0 or the bit itself.
inline void setOutOfLineMemberFunctionFlag(OutOfLineMemberFunctionFlags& flags,
	OutOfLineMemberFunctionFlags bit, bool enabled) {
	flags |= static_cast<OutOfLineMemberFunctionFlags>(
		static_cast<uint8_t>(bit) * static_cast<uint8_t>(enabled));
}

// Out-of-line template member function definition
struct OutOfLineMemberFunction {
	TemplateParameterVector template_params; // Enclosing template parameters in declaration order
	ASTNode function_node; // FunctionDeclarationNode
	SaveHandle body_start; // Handle to saved position of function body for re-parsing
	SaveHandle initializer_list_start{}; // Handle to saved position at ':' for ctor initializer re-parse
	TemplateParamNameVector template_param_names; // Names of template parameters
	// Function template parameters, or the member class's parameters for a
	// two-head plain member (InnerParamsBelongToMemberClass).
	TemplateParameterVector inner_template_params;
	TemplateParamNameVector inner_template_param_names;
	TemplateDefinitionLookupContext definition_lookup_context; // Definition-context lookup boundary for two-phase lookup
	const StructDeclarationNode* pattern_owner_struct_node = nullptr;
	// Trailing requires-clause of a function template definition. Kept so the
	// redeclaration probe can compare constraint formulas with the in-class
	// declaration before adopting its TemplateDeclId.
	std::optional<ASTNode> requires_clause;
	// Published identity of the in-class member template declaration this
	// definition redeclares. Empty when no matching declaration was resolved;
	// instantiation then keeps its existing first-use behaviour.
	TemplateDeclId template_decl_id{};
	// Scanner/definition facts; see OutOfLineMemberFunctionFlags.
	OutOfLineMemberFunctionFlags flags = OutOfLineMemberFunctionFlags::None;
};

// Outer template parameter bindings for member function templates of class templates.
// Stored when a TemplateFunctionDeclarationNode is copied during class template instantiation.
// Used during inner template instantiation to resolve outer template params (e.g., T→int).
struct OuterTemplateBinding {
	// Authoritative grouped bindings when nonempty. The flattened fields below
	// remain derived compatibility views, removed with the legacy engine at 8A.
	std::vector<TemplateBinding> bindings;
	TemplateParamNameVector param_names; // Outer param names (e.g., ["T"])
	TemplateArgumentVector param_args; // Concrete types (e.g., [int])
	TemplateAstNodeVector params; // Original outer template params, preserving variadic/kind metadata
	TemplateArgumentVector all_args; // Full flattened outer arg list, including pack expansions
};

// Out-of-line template static member variable definition
struct OutOfLineMemberVariable {
	TemplateParameterVector template_params; // Template parameters (e.g., <typename T>)
	TemplateParameterVector replay_template_params; // Full replay-visible params (outer + nested member-template params)
	StringHandle member_name; // Name of the static member variable
	ASTNode type_node; // Type of the variable (TypeSpecifierNode)
	std::optional<ASTNode> declaration; // Declaration node for replay-based initializer parsing
	std::optional<ASTNode> initializer; // Initializer expression
	std::optional<SaveHandle> initializer_position; // Saved lexer position at '=' for instantiation-time reparse
	TemplateDefinitionLookupContext definition_lookup_context; // Definition-context lookup boundary for two-phase lookup
	TemplateParamNameVector template_param_names; // Names of template parameters
};

// Out-of-line template nested class definition
// Stores information about patterns like:
//   template<typename T> struct Outer<T>::Inner { ... };     (partial — applies to all instantiations)
//   template<> struct Wrapper<int>::Nested { int x; };       (full — applies only when args match)
struct OutOfLineNestedClass {
	TemplateParameterVector template_params; // Outer template parameters (e.g., <typename T>)
	StringHandle nested_class_name; // Name of the nested class (e.g., "Inner")
	SaveHandle body_start; // Saved position at the struct/class keyword for re-parsing via parse_struct_declaration()
	TemplateParamNameVector template_param_names; // Names of template parameters
	bool is_class = false; // true if 'class', false if 'struct'
	size_t pack_alignment = 0; // Active #pragma pack value at the definition site
	TemplateArgumentVector specialization_args; // For full specializations: concrete args (e.g., <int>). Empty for partial specs.
};

// SFINAE condition for dependent member type probes.
// Stores information about dependent member type checks like "typename T::traits::value_type"
struct SfinaeCondition {
	size_t template_param_index; // Which template parameter (e.g., 0 for T in has_type<T>)
	TemplateParamNameVector member_chain; // The member type chain to check (e.g., traits::value_type)

	SfinaeCondition() : template_param_index(0) {}
	SfinaeCondition(size_t idx, TemplateParamNameVector chain)
		: template_param_index(idx), member_chain(std::move(chain)) {}
};

// Template specialization pattern - represents a pattern like T&, T*, const T, etc.
struct TemplatePattern {
	TemplateParameterVector template_params; // Template parameters (e.g., typename T)
	TemplateArgumentVector pattern_args; // Pattern like T&, T*, etc.
	ASTNode specialized_node; // The AST node for the specialized template
	std::optional<SfinaeCondition> sfinae_condition; // Optional SFINAE check for void_t patterns
	std::optional<ASTNode> requires_clause;

	// Constructor to avoid aggregate initialization issues with mutable cache fields
	TemplatePattern() = default;
	TemplatePattern(TemplateParameterVector tp, TemplateArgumentVector pa,
					ASTNode sn, std::optional<SfinaeCondition> sc)
		: template_params(std::move(tp)), pattern_args(std::move(pa)),
		  specialized_node(std::move(sn)), sfinae_condition(std::move(sc)) {}

	// Cached set of template parameter names for O(1) lookup in matches()/specificity().
	// Built lazily on first access. Assumes template_params is not modified after construction.
	mutable std::unordered_set<StringHandle, StringHandleHash> cached_template_param_names_;
	mutable bool template_param_names_valid_ = false;

	const std::unordered_set<StringHandle, StringHandleHash>& getTemplateParamNames() const {
		if (!template_param_names_valid_) {
			cached_template_param_names_.clear();
			cached_template_param_names_.reserve(template_params.size());
			for (const auto& tp : template_params) {
				cached_template_param_names_.insert(tp.nameHandle());
			}
			template_param_names_valid_ = true;
		}
		return cached_template_param_names_;
	}

	// Builds a TemplateTypeArg from a concrete TypeInfo::TemplateArgInfo for use in deduction.
	// Unlike toTemplateTypeArg() (which is a general-purpose 1:1 conversion that copies all
	// fields including dependent_name), this helper is specifically for building *resolved*
	// parameter bindings (e.g., T=int). It intentionally omits dependent_name because the
	// result represents a concrete type, not a dependent placeholder. It also defaults
	// base_type to TypeCategory::Int for value args with TypeCategory::Invalid, which toTemplateTypeArg does not.
	static TemplateTypeArg createDeducedArgFromConcrete(const TypeInfo::TemplateArgInfo& c) {
		TemplateTypeArg deduced;
		if (c.is_value) {
			deduced.is_value = true;
			deduced.value = c.intValue();
			deduced.setCategory(c.category() != TypeCategory::Invalid ? c.category() : TypeCategory::Int);
		} else {
			deduced.type_index = c.type_index;
			deduced.cv_qualifier = c.cv_qualifier;
			deduced.pointer_depth = static_cast<uint8_t>(c.pointer_depth);
			deduced.ref_qualifier = c.ref_qualifier;
			deduced.pointer_cv_qualifiers = c.pointer_cv_qualifiers;
			deduced.is_array = c.is_array;
			deduced.pointee_array_declarator =
				c.pointee_array_declarator;
			deduced.has_unsized_outer_array_dimension = c.has_unsized_outer_array_dimension;
			deduced.array_dimensions.assign(
				c.array_dimensions.begin(),
				c.array_dimensions.end());
			deduced.assignFunctionSignature(c.function_signature());
		}
		deduced.injected_class_declaration = c.injected_class_declaration;
		deduced.is_template_template_arg = c.is_template_template_arg;
		deduced.template_name_handle = c.template_name;
		deduced.template_decl_id = c.template_decl_id;
		deduced.template_owner_specialization = c.template_owner_specialization();
		return deduced;
	}

	// Records a deduction for a single template parameter name, checking consistency
	// if the parameter was already deduced. Returns false on inconsistency.
	static bool recordDeduction(
		StringHandle param_name,
		const TemplateTypeArg& deduced,
		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>>& param_substitutions) {
		auto sub_it = param_substitutions.find(param_name);
		if (sub_it != param_substitutions.end()) {
			if (!(sub_it->second == deduced)) {
				FLASH_LOG(Templates, Trace, "  FAILED: inconsistent deduction for '",
						  StringTable::getStringView(param_name), "'");
				return false;
			}
		} else {
			param_substitutions[param_name] = deduced;
			FLASH_LOG(Templates, Trace, "  Deduced param '",
					  StringTable::getStringView(param_name), "'");
		}
		return true;
	}

	static bool recordNestedTypeDeduction(StringHandle name, const TypeInfo::TemplateArgInfo& pattern, const TypeInfo::TemplateArgInfo& concrete,
		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>>& substitutions) {
		const auto isObjectPointerShape = [](const TypeInfo::TemplateArgInfo& argument) {
			return !argument.is_value && !argument.is_array && !argument.pointee_array_declarator && argument.ref_qualifier == ReferenceQualifier::None &&
				argument.member_pointer_kind == MemberPointerKind::None && argument.ordered_declarator.empty() && !argument.function_signature().has_value();
		};
		TemplateTypeArg deduced = createDeducedArgFromConcrete(concrete);
		// [temp.deduct.type]: match the pointer layers written around a nested
		// parameter before binding the type below them, as in Wrapper<T**>.
		if (pattern.pointer_depth > 0 && pattern.cv_qualifier == CVQualifier::None && isObjectPointerShape(pattern) && isObjectPointerShape(concrete)) {
			if (concrete.pointer_depth < pattern.pointer_depth) {
				return false;
			}
			const size_t retained_depth = concrete.pointer_depth - pattern.pointer_depth;
			// The flat list starts at the pointee, so match the outer suffix.
			for (size_t index = 0; index < pattern.pointer_depth; ++index) {
				const CVQualifier pattern_cv = index < pattern.pointer_cv_qualifiers.size() ? pattern.pointer_cv_qualifiers[index] : CVQualifier::None;
				const size_t concrete_index = retained_depth + index;
				const auto& pointer_cv = concrete.pointer_cv_qualifiers;
				const CVQualifier concrete_cv = concrete_index < pointer_cv.size() ? pointer_cv[concrete_index] : CVQualifier::None;
				if (pattern_cv != concrete_cv) {
					return false;
				}
			}
			deduced.pointer_depth = checkedPointerDepthToUint8(retained_depth);
			deduced.pointer_cv_qualifiers.resize(std::min(retained_depth, deduced.pointer_cv_qualifiers.size()));
		}
		return recordDeduction(name, deduced, substitutions);
	}

	// An ordered declarator carries the fixed shape of a non-projectable
	// argument: member-pointer owners, array extents, and interleaved pointer
	// components. The flat projection omits those extents, so a pattern whose
	// element type is a template parameter would otherwise absorb the whole
	// argument and let two partials differing only in an extent or an owner
	// both match. An omitted bound keeps matching any extent; a named bound
	// deduces its value from the concrete extent.
	static bool orderedDeclaratorShapeMatches(
		const TemplateTypeArg& pattern_arg,
		const TemplateTypeArg& concrete_arg,
		const std::unordered_set<StringHandle, StringHandleHash>& template_param_names,
		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>>& param_substitutions) {
		if (pattern_arg.ordered_declarator.empty()) {
			return true;
		}
		if (pattern_arg.ordered_declarator.size() != concrete_arg.ordered_declarator.size()) {
			return false;
		}
		size_t array_index = 0;
		for (size_t index = 0; index < pattern_arg.ordered_declarator.size(); ++index) {
			const DeclaratorComponent& pattern_component = pattern_arg.ordered_declarator[index];
			const DeclaratorComponent& concrete_component = concrete_arg.ordered_declarator[index];
			const bool pattern_array = pattern_component.kind == DeclaratorComponentKind::Array || pattern_component.kind == DeclaratorComponentKind::UnknownBoundArray;
			const bool concrete_array = concrete_component.kind == DeclaratorComponentKind::Array ||
				concrete_component.kind == DeclaratorComponentKind::UnknownBoundArray;
			if (pattern_array != concrete_array || pattern_component.cv_qualifier != concrete_component.cv_qualifier) {
				return false;
			}
			if (pattern_array) {
				if (pattern_component.kind == DeclaratorComponentKind::Array) {
					if (concrete_component.kind != DeclaratorComponentKind::Array || pattern_component.payload != concrete_component.payload) {
						return false;
					}
				} else if (array_index < pattern_arg.array_dimension_parameter_names.size()) {
					const StringHandle bound_name = pattern_arg.array_dimension_parameter_names[array_index];
					if (bound_name.isValid() && template_param_names.count(bound_name) != 0) {
						if (concrete_component.kind != DeclaratorComponentKind::Array) {
							return false;
						}
						const TemplateTypeArg bound(static_cast<int64_t>(concrete_component.payload), TypeCategory::Int);
						if (!recordDeduction(bound_name, bound, param_substitutions)) {
							return false;
						}
					}
				}
				++array_index;
				continue;
			}
			if (pattern_component.kind != concrete_component.kind) {
				return false;
			}
			if (pattern_component.kind == DeclaratorComponentKind::MemberObjectPointer || pattern_component.kind == DeclaratorComponentKind::MemberFunctionPointer) {
				const std::optional<EntityId> pattern_owner = tryResolveMemberPointerOwnerEntity(pattern_arg);
				const std::optional<EntityId> concrete_owner = tryResolveMemberPointerOwnerEntity(concrete_arg);
				if (pattern_owner.has_value() && concrete_owner.has_value()) {
					if (*pattern_owner != *concrete_owner) {
						return false;
					}
				} else if (!pattern_owner.has_value() && !template_param_names.count(pattern_arg.member_class_name)) {
					return false;
				}
			}
		}
		return true;
	}

	// The ordered spine belongs to the pattern, not to the deduced parameter:
	// `T (Owner::*)[3]` deduces T from the element type after the shape check.
	static TemplateTypeArg deduceArgFromOrderedPattern(const TemplateTypeArg& concrete_arg, const TemplateTypeArg& pattern_arg) {
		// The shared strip helper already drops the flat array extension when
		// its pattern argument is an array; the ordered spine is the only
		// additional shape this path has to remove.
		TemplateTypeArg array_pattern = pattern_arg;
		array_pattern.is_array = true;
		TemplateTypeArg deduced = deduceArgFromPattern(concrete_arg, array_pattern);
		if (!pattern_arg.ordered_declarator.empty()) {
			deduced.ordered_declarator.clear();
			deduced.is_array = false;
			deduced.pointee_array_declarator = false;
			deduced.member_pointer_kind = MemberPointerKind::None;
			deduced.member_class_name = StringHandle{};
		}
		return deduced;
	}

	template <typename PatternArg>
	static std::optional<StringHandle> getPatternParameterName(
		const PatternArg& pattern_arg,
		const std::unordered_set<StringHandle, StringHandleHash>& template_param_names) {
		if (pattern_arg.dependent_name.isValid() && template_param_names.count(pattern_arg.dependent_name)) {
			return pattern_arg.dependent_name;
		}
		if (const TypeInfo* pattern_type_info = tryGetTypeInfo(pattern_arg.type_index);
			pattern_type_info != nullptr) {
			StringHandle name = pattern_type_info->name();
			if (name.isValid() && template_param_names.count(name)) {
				return name;
			}
		}
		return std::nullopt;
	}

	static bool matchInnerArgs(
		const TemplateArgInfoVector& pattern_inner_args,
		const TemplateArgInfoVector& concrete_inner_args,
		const std::unordered_set<StringHandle, StringHandleHash>& template_param_names,
		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>>& param_substitutions,
		int nested_arg_depth) {
		const bool has_trailing_pack =
			!pattern_inner_args.empty() &&
			pattern_inner_args.back().is_pack &&
			getPatternParameterName(pattern_inner_args.back(), template_param_names).has_value();
		if (!has_trailing_pack && pattern_inner_args.size() != concrete_inner_args.size()) {
			FLASH_LOG(Templates, Trace, "  FAILED: inner arg count mismatch: pattern=",
					  pattern_inner_args.size(), " concrete=", concrete_inner_args.size());
			return false;
		}
		if (has_trailing_pack && concrete_inner_args.size() < pattern_inner_args.size() - 1) {
			FLASH_LOG(Templates, Trace, "  FAILED: inner pack pattern has too few concrete args");
			return false;
		}

		const size_t fixed_inner_count =
			has_trailing_pack ? pattern_inner_args.size() - 1 : pattern_inner_args.size();
		for (size_t inner_index = 0; inner_index < fixed_inner_count; ++inner_index) {
			const auto& p_inner = pattern_inner_args[inner_index];
			const auto& c_inner = concrete_inner_args[inner_index];

			FLASH_LOG(Templates, Trace, "  Inner arg[", inner_index, "]: p_inner.is_value=", p_inner.is_value,
					  " category=", static_cast<int>(p_inner.category()),
					  " type_index=", p_inner.type_index,
					  " | c_inner.is_value=", c_inner.is_value,
					  " category=", static_cast<int>(c_inner.category()));

			if (!matchNestedArg(p_inner, c_inner, template_param_names, param_substitutions, nested_arg_depth)) {
				return false;
			}
		}
		if (has_trailing_pack) {
			StringHandle pack_name =
				*getPatternParameterName(pattern_inner_args.back(), template_param_names);
			if (fixed_inner_count < concrete_inner_args.size()) {
				TemplateTypeArg pack_representative =
					createDeducedArgFromConcrete(concrete_inner_args[fixed_inner_count]);
				pack_representative.is_pack = true;
				if (!recordDeduction(pack_name, pack_representative, param_substitutions)) {
					return false;
				}
			}
		}
		return true;
	}

	// Maximum nesting depth for recursive template argument matching/scoring.
	// Prevents stack overflow on pathological or circular TypeInfo chains.
	// Real-world C++ template nesting is shallow; 64 is generous.
	static constexpr int MAX_NESTED_ARG_DEPTH = 64;

	// Recursive helper: matches a single inner template argument (possibly itself a nested
	// template instantiation) against a concrete inner argument, deducing template parameter
	// substitutions. Handles arbitrarily deep nesting such as Pair<Pair<A,B>, Pair<C,D>>.
	static bool matchNestedArg(
		const TypeInfo::TemplateArgInfo& p,
		const TypeInfo::TemplateArgInfo& c,
		const std::unordered_set<StringHandle, StringHandleHash>& template_param_names,
		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>>& param_substitutions,
		int depth = 0) {
		if (depth >= MAX_NESTED_ARG_DEPTH) {
			FLASH_LOG(Templates, Trace, "  FAILED: matchNestedArg recursion depth limit exceeded (", depth, ")");
			return false;
		}
		// Check if p is a UserDefined/Struct type (or legacy Invalid category) — could be a param name or a nested template instantiation
		if (!p.is_value && (is_struct_type(p.category()) || p.category() == TypeCategory::Invalid)) {
			if (const TypeInfo* p_ti = tryGetTypeInfo(p.type_index)) {
				if (p_ti->isTemplateInstantiation()) {
					// Nested template instantiation (e.g., Pair<A,B>): verify same base template and recurse
					ResolvedAliasTypeInfo concrete_alias = resolveAliasTypeInfo(c.type_index);
					const TypeInfo* c_ti = concrete_alias.terminal_type_info;
					if (!c_ti || !is_struct_type(concrete_alias.type_index.category())) {
						FLASH_LOG(Templates, Trace, "  FAILED: nested pattern is template instantiation but concrete is not UserDefined/Struct");
						return false;
					}
					StringHandle p_base = p_ti->baseTemplateName();
					StringHandle c_base = c_ti->isTemplateInstantiation() ? c_ti->baseTemplateName() : c_ti->name();
					if (p_base != c_base) {
						FLASH_LOG(Templates, Trace, "  FAILED: nested template base mismatch");
						return false;
					}
					const auto& np = p_ti->templateArgs();
					const auto& nc = c_ti->templateArgs();
					if (!matchInnerArgs(np, nc, template_param_names, param_substitutions, depth + 1)) {
						return false;
					}
					return true;
				}
				// Simple template parameter name (e.g., T, U)
				StringHandle inner_name = p_ti->name();
				if (inner_name.isValid() && template_param_names.count(inner_name)) {
					return recordNestedTypeDeduction(inner_name, p, c, param_substitutions);
				}
			} else if (p.dependent_name.isValid() && template_param_names.count(p.dependent_name)) {
				return recordNestedTypeDeduction(p.dependent_name, p, c, param_substitutions);
			}
		}
		// Value parameter deduction
		if (p.is_value && c.is_value) {
			if (p.dependent_name.isValid() && template_param_names.count(p.dependent_name)) {
				return recordDeduction(p.dependent_name, createDeducedArgFromConcrete(c), param_substitutions);
			}
			if (p.intValue() != c.intValue()) {
				FLASH_LOG(Templates, Trace, "  FAILED: inner value mismatch");
				return false;
			}
			return true;
		}
		// Handle non-type template parameter placeholder stored without is_value=true:
		// When p is a dependent name placeholder (category=Invalid or no valid type_index)
		// and the concrete arg is a value, treat p as a non-type param and deduce.
		if (!p.is_value && c.is_value) {
			if (p.dependent_name.isValid() && template_param_names.count(p.dependent_name)) {
				return recordDeduction(p.dependent_name, createDeducedArgFromConcrete(c), param_substitutions);
			}
		}
		if (p.is_value != c.is_value) {
			FLASH_LOG(Templates, Trace, "  FAILED: inner arg value/type mismatch");
			return false;
		}
		// Concrete type must match exactly
		if (p.category() != c.category()) {
			FLASH_LOG(Templates, Trace, "  FAILED: inner concrete type mismatch");
			return false;
		}
		if (needs_type_index(p.category()) && p.type_index != c.type_index) {
			FLASH_LOG(Templates, Trace, "  FAILED: inner concrete type_index mismatch");
			return false;
		}
		return true;
	}

	static StringHandle findSignatureParameter(TypeIndex pattern_type, const std::unordered_set<StringHandle, StringHandleHash>& template_param_names) {
		bool has_valid_type_index = pattern_type.is_valid();
		bool is_template_param_candidate = (pattern_type.category() == TypeCategory::UserDefined) ||
										   (pattern_type.category() == TypeCategory::Invalid && has_valid_type_index &&
											!getTypeInfo(pattern_type).isTemplateInstantiation());
		if (is_template_param_candidate && has_valid_type_index) {
			StringHandle param_name = getTypeInfo(pattern_type).name();
			if (param_name.isValid() && template_param_names.count(param_name)) {
				return param_name;
			}
		}
		return {};
	}

	static bool matchFunctionSignatureType(TypeIndex pattern_type, TypeIndex concrete_type,
		const std::unordered_set<StringHandle, StringHandleHash>& template_param_names,
		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>>& param_substitutions) {
		if (const StringHandle parameter = findSignatureParameter(pattern_type, template_param_names); parameter.isValid()) {
			TemplateTypeArg deduced;
			deduced.type_index = concrete_type;
			return recordDeduction(parameter, deduced, param_substitutions);
		}
		return FlashCpp::equalTypeIndexIdentity(pattern_type, concrete_type);
	}

	using SignaturePair = std::pair<const FunctionSignature*, const FunctionSignature*>;

	enum class SignatureMatchMode : uint8_t {
		Argument,
		PartialOrdering,
	};

	static std::vector<DeclaratorComponent> signatureTypeShape(TypeSpecifierNode& type, bool function_parameter) {
		std::vector<DeclaratorComponent> shape;
		appendDeclaratorShapeForSubstitution(type, shape);
		if (type.is_function_pointer()) {
			const auto outer_pointer = std::ranges::find(shape, DeclaratorComponentKind::Pointer, &DeclaratorComponent::kind);
			if (outer_pointer != shape.end()) {
				outer_pointer->cv_qualifier |= type.cv_qualifier();
				type.set_cv_qualifier(CVQualifier::None);
			} else if (!type.has_ordered_declarator()) {
				shape.push_back(DeclaratorComponent::pointer(type.cv_qualifier()));
				type.set_cv_qualifier(CVQualifier::None);
			}
		}
		if (function_parameter) {
			// C++20 [dcl.fct]/5 adjusts function and array parameters to pointers and removes top-level parameter cv.
			if (shape.empty() && type.has_function_signature() && !type.has_member_class()) {
				shape.push_back(DeclaratorComponent::pointer(CVQualifier::None));
			} else if (shape.empty()) {
				type.set_cv_qualifier(CVQualifier::None);
			} else if (shape.front().kind == DeclaratorComponentKind::Array || shape.front().kind == DeclaratorComponentKind::UnknownBoundArray) {
				shape.front() = DeclaratorComponent::pointer(CVQualifier::None);
			} else if (shape.front().kind == DeclaratorComponentKind::Function) {
				shape.insert(shape.begin(), DeclaratorComponent::pointer(CVQualifier::None));
			} else {
				shape.front().cv_qualifier = CVQualifier::None;
			}
		}
		return shape;
	}

	static std::optional<TemplateTypeArg> deduceStructuredSignatureType(std::span<const DeclaratorComponent> pattern_shape,
		CVQualifier pattern_cv, const FunctionType& concrete, bool function_parameter) {
		TypeSpecifierNode concrete_type = typeSpecifierFromFunctionType(concrete);
		auto concrete_shape = signatureTypeShape(concrete_type, function_parameter);
		// C++20 [temp.deduct.type]/2,8 combines deductions from each type pair.
		// Match the written declarator first. For T* vs int**, T binds to int*.
		if (pattern_shape.size() > concrete_shape.size() || !std::equal(pattern_shape.begin(), pattern_shape.end(), concrete_shape.begin())) {
			return std::nullopt;
		}
		concrete_shape.erase(concrete_shape.begin(), concrete_shape.begin() + static_cast<std::ptrdiff_t>(pattern_shape.size()));
		CVQualifier cv = concrete_type.cv_qualifier();
		CVQualifier& deduced_cv = !concrete_shape.empty() && concrete_shape.front().kind == DeclaratorComponentKind::Pointer
			? concrete_shape.front().cv_qualifier : cv;
		const auto required_cv = static_cast<uint8_t>(pattern_cv);
		const auto available_cv = static_cast<uint8_t>(deduced_cv);
		if ((available_cv & required_cv) != required_cv) {
			return std::nullopt;
		}
		deduced_cv = static_cast<CVQualifier>(available_cv & ~required_cv);
		if (concrete.callable_signature != nullptr && (concrete_shape.empty() || concrete_shape.back().kind == DeclaratorComponentKind::Pointer)) {
			const TypeIndex type = concrete_shape.empty() ? concrete.callable_signature->return_type_index : nativeTypeIndex(TypeCategory::FunctionPointer);
			concrete_type.set_type_index(type);
		}
		concrete_type.set_cv_qualifier(cv);
		concrete_type.clear_declarator_shape();
		concrete_type.set_ordered_declarator(std::move(concrete_shape));
		concrete_type.set_pack_expansion(false);
		return TemplateTypeArg(concrete_type);
	}

	static bool matchStructuredSignatureType(const FunctionType& pattern, const FunctionType& concrete, bool function_parameter,
		const std::unordered_set<StringHandle, StringHandleHash>& template_param_names,
		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>>& param_substitutions, std::vector<SignaturePair>& pending) {
		TypeSpecifierNode pattern_type = typeSpecifierFromFunctionType(pattern);
		const auto pattern_shape = signatureTypeShape(pattern_type, function_parameter);
		const StringHandle parameter = pattern.callable_signature ? StringHandle{} : findSignatureParameter(pattern.type_index, template_param_names);
		if (parameter.isValid()) {
			const auto deduction = deduceStructuredSignatureType(pattern_shape, pattern_type.cv_qualifier(), concrete, function_parameter);
			return deduction.has_value() && recordDeduction(parameter, *deduction, param_substitutions);
		}
		TypeSpecifierNode concrete_type = typeSpecifierFromFunctionType(concrete);
		const auto concrete_shape = signatureTypeShape(concrete_type, function_parameter);
		if (pattern_shape != concrete_shape || pattern_type.cv_qualifier() != concrete_type.cv_qualifier() ||
			pattern.member_class_name != concrete.member_class_name || (pattern.callable_signature == nullptr) != (concrete.callable_signature == nullptr)) {
			return false;
		}
		if (pattern.callable_signature != nullptr) {
			pending.emplace_back(pattern.callable_signature, concrete.callable_signature);
			return true;
		}
		return FlashCpp::equalTypeIndexIdentity(pattern.type_index, concrete.type_index);
	}

	static bool matchMemberPointerClassName(
		StringHandle pattern_class_name,
		StringHandle concrete_class_name,
		const std::unordered_set<StringHandle, StringHandleHash>& template_param_names,
		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>>& param_substitutions) {
		if (!pattern_class_name.isValid() || !concrete_class_name.isValid()) {
			return pattern_class_name == concrete_class_name;
		}

		if (template_param_names.count(pattern_class_name)) {
			auto type_it = getTypesByNameMap().find(concrete_class_name);
			if (type_it == getTypesByNameMap().end() || type_it->second == nullptr) {
				return false;
			}

			TemplateTypeArg deduced;
			deduced.type_index = type_it->second->type_index_;
			return recordDeduction(pattern_class_name, deduced, param_substitutions);
		}

		return pattern_class_name == concrete_class_name;
	}

	static CallingConvention normalizeCallingConventionForTemplatePatternMatch(
		CallingConvention calling_convention) {
		return calling_convention == CallingConvention::Default
			? CallingConvention::Cdecl
			: calling_convention;
	}

	// Only a trailing parameter pack can consume a variable concrete tail.
	static const FunctionType* trailingSignaturePack(const FunctionSignature& signature) {
		const auto& parameters = signature.parameter_types();
		if (parameters.empty() || !parameters.back().is_pack_expansion) return nullptr;
		for (size_t index = 0; index + 1 < parameters.size(); ++index) {
			if (parameters[index].is_pack_expansion) return nullptr;
		}
		return &parameters.back();
	}

	static StringHandle signaturePackName(const FunctionType& pack) {
		if (pack.template_parameter_name.isValid()) return pack.template_parameter_name;
		const TypeInfo* name_info = tryGetTypeInfo(pack.type_index);
		return name_info != nullptr ? name_info->name() : StringHandle{};
	}

	// [temp.deduct.type]/10: deduce one pack element from each remaining parameter.
	static bool deduceTrailingSignaturePack(const FunctionType& pack, std::span<const FunctionType> concrete_parameters,
		const std::unordered_set<StringHandle, StringHandleHash>& template_param_names, std::vector<TemplateBinding>& signature_packs) {
		const StringHandle pack_name = signaturePackName(pack);
		if (!pack_name.isValid() || !template_param_names.contains(pack_name) || pack.callable_signature != nullptr) {
			return false;
		}
		TypeSpecifierNode pattern_type = typeSpecifierFromFunctionType(pack);
		const auto pattern_shape = signatureTypeShape(pattern_type, true);
		TemplateBinding& binding = signature_packs.emplace_back(TemplateBinding{pack_name, TemplateParameterKind::Type, true, {}});
		binding.args.reserve(concrete_parameters.size());
		for (const FunctionType& concrete_parameter : concrete_parameters) {
			auto deduction = deduceStructuredSignatureType(pattern_shape, pattern_type.cv_qualifier(), concrete_parameter, true);
			if (!deduction.has_value()) {
				return false;
			}
			binding.args.push_back(std::move(*deduction));
		}
		return true;
	}

	static bool matchSignatureComponents(const FunctionSignature& pattern_sig, const FunctionSignature& concrete_sig,
		const std::unordered_set<StringHandle, StringHandleHash>& template_param_names,
		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>>& param_substitutions,
		std::vector<SignaturePair>& pending, std::vector<TemplateBinding>& signature_packs, SignatureMatchMode mode) {
		const FunctionType* pack = trailingSignaturePack(pattern_sig);
		const size_t pattern_parameter_count = pattern_sig.parameter_type_indices.size();
		const size_t concrete_parameter_count = concrete_sig.parameter_type_indices.size();
		// [temp.deduct.type]/10: an argument pack can match only a parameter
		// pack. Its symbolic element does not satisfy any fixed parameter.
		if (mode == SignatureMatchMode::PartialOrdering && trailingSignaturePack(concrete_sig) != nullptr &&
			(pack == nullptr || pattern_parameter_count > concrete_parameter_count)) {
			return false;
		}
		const bool pack_matches = pack != nullptr && concrete_parameter_count + 1 >= pattern_parameter_count;
		if ((pack == nullptr ? pattern_parameter_count != concrete_parameter_count : !pack_matches) ||
			pattern_sig.linkage != concrete_sig.linkage ||
			normalizeCallingConventionForTemplatePatternMatch(pattern_sig.calling_convention) !=
				normalizeCallingConventionForTemplatePatternMatch(concrete_sig.calling_convention) ||
			pattern_sig.is_variadic != concrete_sig.is_variadic ||
			pattern_sig.is_const != concrete_sig.is_const ||
			pattern_sig.is_volatile != concrete_sig.is_volatile ||
			pattern_sig.function_reference_qualifier != concrete_sig.function_reference_qualifier ||
			pattern_sig.is_noexcept != concrete_sig.is_noexcept) {
			return false;
		}
		// [except.spec]/13: a dependent noexcept(expr) is retained as a
		// context-local ExprId until substitution. Two different expressions
		// both leave `is_noexcept` false, so the boolean comparison alone would
		// let the wrong exception specification select this partial. Compare the
		// published identity when both sides carry one; a concrete signature
		// without a dependent specification stays a non-deduced context and is
		// still matched by the boolean check above.
		if (pattern_sig.dependent_noexcept && concrete_sig.dependent_noexcept &&
			pattern_sig.dependent_noexcept != concrete_sig.dependent_noexcept) {
			return false;
		}
		const size_t fixed_count = pack != nullptr ? pattern_parameter_count - 1 : pattern_parameter_count;
		if (pattern_sig.hasStructuredTypes() && concrete_sig.hasStructuredTypes()) {
			if (!matchStructuredSignatureType(pattern_sig.return_type(), concrete_sig.return_type(), false, template_param_names,
				param_substitutions, pending)) {
				return false;
			}
			for (size_t index = 0; index < fixed_count; ++index) {
				if (!matchStructuredSignatureType(pattern_sig.parameter_types()[index], concrete_sig.parameter_types()[index], true,
					template_param_names, param_substitutions, pending)) {
					return false;
				}
			}
		} else {
			if (pattern_sig.return_pointer_depth != concrete_sig.return_pointer_depth ||
				pattern_sig.return_reference_qualifier != concrete_sig.return_reference_qualifier) {
				return false;
			}
			if (!matchFunctionSignatureType(
					pattern_sig.return_type_index, concrete_sig.return_type_index,
					template_param_names, param_substitutions)) {
				return false;
			}
			for (size_t index = 0; index < fixed_count; ++index) {
				if (!matchFunctionSignatureType(
						pattern_sig.parameter_type_indices[index], concrete_sig.parameter_type_indices[index],
						template_param_names, param_substitutions)) {
					return false;
				}
			}
		}
		if (pack != nullptr) {
			const auto parameters = concrete_sig.parameter_types();
			if (parameters.size() != concrete_parameter_count ||
				!deduceTrailingSignaturePack(*pack, parameters.subspan(fixed_count), template_param_names, signature_packs)) {
				return false;
			}
		}
		return true;
	}

	static bool matchFunctionSignature(const TemplateTypeArg& pattern_arg, const TemplateTypeArg& concrete_arg,
		const std::unordered_set<StringHandle, StringHandleHash>& template_param_names,
		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>>& param_substitutions,
		std::vector<TemplateBinding>& signature_packs, SignatureMatchMode mode) {
		const FunctionSignature* pattern = pattern_arg.functionSignatureOrNull();
		const FunctionSignature* concrete = concrete_arg.functionSignatureOrNull();
		if (pattern == nullptr || concrete == nullptr) {
			return pattern == concrete;
		}
		if ((pattern_arg.category() == TypeCategory::FunctionPointer) != (concrete_arg.category() == TypeCategory::FunctionPointer)) {
			return false;
		}
		// C++20 [dcl.ptr]/1 makes each pointer level's cv part of the type.
		if (pattern_arg.category() == TypeCategory::FunctionPointer) {
			TypeSpecifierNode pattern_type = typeSpecifierFromTemplateTypeArgProjection(pattern_arg);
			TypeSpecifierNode concrete_type = typeSpecifierFromTemplateTypeArgProjection(concrete_arg);
			if (signatureTypeShape(pattern_type, false) != signatureTypeShape(concrete_type, false)) {
				return false;
			}
		}
		// Nested callable components are matched on a worklist, with one shared set of deductions.
		std::vector<SignaturePair> pending;
		do {
			if (!matchSignatureComponents(*pattern, *concrete, template_param_names, param_substitutions, pending, signature_packs, mode)) {
				return false;
			}
			if (pending.empty()) {
				return true;
			}
			pattern = pending.back().first;
			concrete = pending.back().second;
			pending.pop_back();
		} while (true);
	}

	static bool matchArgument(const TemplateTypeArg& pattern_arg, const TemplateTypeArg& concrete_arg,
		const std::unordered_set<StringHandle, StringHandleHash>& template_param_names,
		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>>& param_substitutions,
		std::span<const TemplateParameterNode> template_params, std::vector<TemplateBinding>& signature_packs, SignatureMatchMode mode) {
		// Find the template parameter name for this pattern position
		// The pattern_arg contains the type from the pattern (e.g., T for pattern T&)
		// We need to check if the base types match and the modifiers match

		// Pattern matching rules:
		// 1. If pattern is "T&" and concrete is "int&", then T=int (reference match)
		// 2. If pattern is "T&&" and concrete is "int&&", then T=int (rvalue reference match)
		// 3. If pattern is "T*" and concrete is "int*", then T=int (pointer match)
		// 4. If pattern is "T**" and concrete is "int**", then T=int (double pointer match)
		// 5. If pattern is "const T" and concrete is "const int", then T=int (const match)
		// 6. If pattern is "T" and concrete is "int", then T=int (exact match)
		// 7. Explicit reference/pointer/const modifiers must match

		const TypeInfo* pattern_arg_type_info = tryGetTypeInfo(pattern_arg.type_index);
		const std::optional<StringHandle> pattern_parameter_name = getPatternParameterName(pattern_arg, template_param_names);
		const bool pattern_arg_is_template_instantiation = pattern_arg_type_info && pattern_arg_type_info->isTemplateInstantiation();
		const bool is_direct_type_template_parameter = pattern_arg.is_dependent && pattern_arg.isTypeArgument() && pattern_parameter_name.has_value();
		const bool pattern_arg_is_deduced_type_param = is_direct_type_template_parameter || ((pattern_arg.category() == TypeCategory::UserDefined ||
			  pattern_arg.category() == TypeCategory::Invalid) && !pattern_arg_is_template_instantiation);
		// A bare dependent type parameter represents the complete template
		// argument.  For example, the pattern `Invoker<Callable, First>` must
		// match `Invoker<F&, T&>` and preserve those reference qualifiers in the
		// deduction.  Qualifiers written around the parameter (`T&`, `const T`,
		// `T*`, ...) remain structural pattern requirements below.
		// An ordered declarator is a written pattern shape even when the flat
		// projection shows only its element type, so it cannot be absorbed into
		// the deduced parameter or the whole argument would match every owner
		// and array extent.
		const bool has_ordered_spine = !pattern_arg.ordered_declarator.empty();
		const bool direct_whole_type_deduction = is_direct_type_template_parameter && pattern_arg.ref_qualifier == ReferenceQualifier::None &&
			pattern_arg.cv_qualifier == CVQualifier::None && pattern_arg.pointer_depth == 0 && !pattern_arg.is_array &&
			pattern_arg.member_pointer_kind == MemberPointerKind::None && !pattern_arg.hasFunctionSignature() && !has_ordered_spine;
		// A pattern whose base is a bare deduced type parameter and whose own
		// cv or array shape is absent absorbs those from the concrete argument
		// into the deduced parameter: `T&` matches `const int&` (T = const int)
		// and `int(&)[3]` (T = int[3]). An explicit `const T` or `T[N]` keeps
		// its qualifier structural because the pattern carries it.
		const bool deduced_absorbs_cv = pattern_arg_is_deduced_type_param && pattern_arg.cv_qualifier == CVQualifier::None;
		const bool deduced_absorbs_array = pattern_arg_is_deduced_type_param && !pattern_arg.is_array;

		// Check if modifiers match
		if (!direct_whole_type_deduction && pattern_arg.ref_qualifier != concrete_arg.ref_qualifier) {
			FLASH_LOG(Templates, Trace, "  FAILED: ref_qualifier mismatch");
			return false;
		}
		if (!patternPointerDepthMatches( pattern_arg, concrete_arg, pattern_arg_is_deduced_type_param)) {
			FLASH_LOG(Templates, Trace, "  FAILED: pointer_depth mismatch");
			return false;
		}
		if (!direct_whole_type_deduction && !deduced_absorbs_cv && pattern_arg.cv_qualifier != concrete_arg.cv_qualifier) {
			FLASH_LOG(Templates, Trace, "  FAILED: cv_qualifier mismatch");
			return false;
		}
		if (!direct_whole_type_deduction && !deduced_absorbs_array && pattern_arg.is_array != concrete_arg.is_array) {
			FLASH_LOG(Templates, Trace, "  FAILED: array-ness mismatch");
			return false;
		}
		// Check array size matching
		// - If pattern has no size (T[]), it matches any array
		// - If pattern has SIZE_MAX (T[N] where N is template param), it matches any sized array but not unsized arrays
		// - If pattern has a specific size (T[3]), it must match exactly
		if (pattern_arg.is_array && pattern_arg.array_size().has_value() && concrete_arg.array_size().has_value()) {
			// Both have sizes - check if they match and deduce a direct bound parameter.
			if (*pattern_arg.array_size() != SIZE_MAX && *pattern_arg.array_size() != *concrete_arg.array_size()) {
				FLASH_LOG(Templates, Trace, "  FAILED: array size mismatch");
				return false;
			}
			if (*pattern_arg.array_size() == SIZE_MAX && !pattern_arg.array_dimension_parameter_names.empty() &&
				pattern_arg.array_dimension_parameter_names[0].isValid()) {
				const StringHandle dimension_parameter_name = pattern_arg.array_dimension_parameter_names[0];
				TypeCategory dimension_type = TypeCategory::Int;
				for (const TemplateParameterNode& template_param : template_params) {
					if (template_param.nameHandle() == dimension_parameter_name && template_param.kind() == TemplateParameterKind::NonType) {
						if (template_param.has_type()) {
							dimension_type = template_param.type_specifier_node().type();
						}
						break;
					}
				}
				TemplateTypeArg dimension_arg( static_cast<int64_t>(*concrete_arg.array_size()), dimension_type);
				if (!recordDeduction( dimension_parameter_name, dimension_arg, param_substitutions)) {
					return false;
				}
			}
		} else if (pattern_arg.is_array && pattern_arg.array_size().has_value() && *pattern_arg.array_size() == SIZE_MAX) {
			// Pattern has SIZE_MAX (like T[N]) but concrete has no size (like int[])
			// This should not match - T[N] requires a sized array
			if (!concrete_arg.array_size().has_value()) {
				FLASH_LOG(Templates, Trace, "  FAILED: pattern requires sized array but concrete is unsized");
				return false;
			}
		}
		if (!direct_whole_type_deduction && pattern_arg.member_pointer_kind != concrete_arg.member_pointer_kind) {
			FLASH_LOG(Templates, Trace, "  FAILED: member pointer kind mismatch");
			return false;
		}
		const bool ordered_owner_identity_checked = has_ordered_spine && tryResolveMemberPointerOwnerEntity(pattern_arg).has_value() &&
			tryResolveMemberPointerOwnerEntity(concrete_arg).has_value();
		if (!direct_whole_type_deduction && !ordered_owner_identity_checked &&
			!matchMemberPointerClassName( pattern_arg.member_class_name, concrete_arg.member_class_name, template_param_names, param_substitutions)) {
			FLASH_LOG(Templates, Trace, "  FAILED: member pointer class mismatch");
			return false;
		}
		if (!pattern_arg.hasFunctionSignature() && !orderedDeclaratorShapeMatches(pattern_arg, concrete_arg, template_param_names, param_substitutions)) {
			FLASH_LOG(Templates, Trace, "  FAILED: ordered declarator shape mismatch");
			return false;
		}

		const bool bare_function_argument = pattern_arg.hasFunctionSignature() && pattern_arg.category() != TypeCategory::FunctionPointer &&
			pattern_arg.category() != TypeCategory::MemberFunctionPointer && pattern_arg.category() != TypeCategory::MemberObjectPointer;
		const bool structured_callable_argument = pattern_arg.hasFunctionSignature() && pattern_arg.functionSignature().hasStructuredTypes() &&
			pattern_arg.category() == concrete_arg.category();
		if ((bare_function_argument || pattern_arg.category() == TypeCategory::FunctionPointer || pattern_arg.category() == TypeCategory::MemberFunctionPointer) &&
			!matchFunctionSignature(pattern_arg, concrete_arg, template_param_names, param_substitutions, signature_packs, mode)) {
			FLASH_LOG(Templates, Trace, "  FAILED: function signature mismatch");
			return false;
		}
		// C++20 [temp.class.spec.match]/2 and [temp.deduct.type]/3 deduce through
		// the callable's return type, parameter types, and any member-pointer owner,
		// not from the whole argument. The whole-argument path below would re-bind a
		// return/parameter name to the callable itself, which disagrees with the
		// signature binding as soon as the callable carries its own declarator
		// shape, such as `T (**)(T)`. The outer category check keeps `T (*)(T)` from
		// absorbing a bare `int(int)` argument, whose category follows the return
		// type. A trailing signature pack ([temp.deduct.call]/1) is bound from the
		// remaining concrete parameters and consumes the whole tail.
		if (bare_function_argument || structured_callable_argument) {
			return true;
		}

		// For pattern matching, we need to extract the template parameter name
		// The pattern_arg.base_type is UserDefined and represents the template parameter
		// We need to get the parameter name from template_params

		// The pattern_arg.base_type tells us which template parameter this is
		// For partial specialization Derived<T*, T>, both pattern args refer to the SAME
		// template parameter T, so we can't use position i

		// Find which template parameter this pattern arg refers to
		// base_type == TypeCategory::UserDefined means it's a template parameter reference
		// BUT it could also be a dependent template instantiation placeholder
		// (e.g., ratio<_Num, _Den> stored as UserDefined with isTemplateInstantiation())
		// Struct-type template instantiation patterns (e.g., Pair<A,B> where Pair is a struct
		// template) must reach the template instantiation handler below, not the concrete
		// type check. Detect that case up front.
		const bool is_struct_template_inst = (is_struct_type(pattern_arg.category()) || pattern_arg.category() == TypeCategory::Invalid) &&
			pattern_arg_is_template_instantiation;

		// pattern_arg is a template parameter placeholder if it is UserDefined, or if category is
		// Invalid (legacy TypeIndex) and the type_index points to a non-instantiation struct entry.
		bool is_userdefined_param = is_direct_type_template_parameter || (pattern_arg.category() == TypeCategory::UserDefined) ||
									(pattern_arg.category() == TypeCategory::Invalid && pattern_arg_type_info && !pattern_arg_type_info->isTemplateInstantiation());

		if (pattern_arg.is_dependent && pattern_arg.is_template_template_arg) {
			auto template_parameter_name = getPatternParameterName(pattern_arg, template_param_names);
			if (!template_parameter_name.has_value() || !concrete_arg.is_template_template_arg) {
				FLASH_LOG(Templates, Trace, "  FAILED: template-template pattern identity mismatch");
				return false;
			}
			if (!recordDeduction( *template_parameter_name, concrete_arg, param_substitutions)) {
				return false;
			}
			return true;
		}

		if (pattern_arg.is_dependent && pattern_arg.is_value) {
			auto value_parameter_name = getPatternParameterName(pattern_arg, template_param_names);
			if (!value_parameter_name.has_value()) {
				FLASH_LOG(Templates, Trace, "  FAILED: dependent value pattern has no deducible parameter identity");
				return false;
			}
			if (!recordDeduction(*value_parameter_name, concrete_arg, param_substitutions)) {
				return false;
			}
			return true;
		}

		if (!is_userdefined_param && !is_struct_template_inst) {
			// This is a concrete type or value in the pattern
			// (e.g., partial specialization Container<int, T> or enable_if<true, T>)
			// The concrete type/value must match exactly
			FLASH_LOG(Templates, Trace, "  Pattern argument: concrete type/value check");
			FLASH_LOG(Templates, Trace, "    pattern_arg.category=", static_cast<int>(pattern_arg.category()),
					  " concrete_arg.category=", static_cast<int>(concrete_arg.category()));
			FLASH_LOG(Templates, Trace, "    pattern_arg.is_value=", pattern_arg.is_value, " concrete_arg.is_value=", concrete_arg.is_value);
			if (pattern_arg.is_value && concrete_arg.is_value) {
				FLASH_LOG(Templates, Trace, "    pattern_arg.value=", pattern_arg.value, " concrete_arg.value=", concrete_arg.value);
			}
			if (pattern_arg.category() != concrete_arg.category()) {
				// For non-type value parameters, Bool and Int are interchangeable
				// (e.g., template<bool B> with default false stored as Bool vs Int)
				bool compatible_value_types = pattern_arg.is_value && concrete_arg.is_value &&
											  ((pattern_arg.category() == TypeCategory::Bool && concrete_arg.category() == TypeCategory::Int) ||
											   (pattern_arg.category() == TypeCategory::Int && concrete_arg.category() == TypeCategory::Bool));
				if (!compatible_value_types) {
					FLASH_LOG(Templates, Trace, "    FAILED: base types don't match");
					return false;
				}
			}
			// For non-type template parameters, also check the value matches
			if (pattern_arg.is_value && concrete_arg.is_value) {
				if (!(pattern_arg.valueIdentity() == concrete_arg.valueIdentity())) {
					FLASH_LOG(Templates, Trace, "    FAILED: values don't match");
					return false; // Different values - no match
				}
			} else if (pattern_arg.is_value != concrete_arg.is_value) {
				FLASH_LOG(Templates, Trace, "    FAILED: is_value flags don't match");
				return false; // One is value, one is type - no match
			}
			FLASH_LOG(Templates, Trace, "    SUCCESS: concrete type/value matches");
			return true; // Concrete pattern arguments do not produce substitutions.
		}

		// Check if this UserDefined/Struct pattern arg is a dependent template instantiation
		// (e.g., ratio<_Num, _Den> stored as UserDefined, or Pair<A,B> stored as Struct)
		// If so, the concrete arg must be a template instantiation of the same base template
		if (const TypeInfo* pattern_type_info = tryGetTypeInfo(pattern_arg.type_index)) {
			if (pattern_type_info->isTemplateInstantiation()) {
				// Pattern is a template instantiation — concrete must match base template
				StringHandle pattern_base = pattern_type_info->baseTemplateName();
				ResolvedAliasTypeInfo concrete_alias = resolveAliasTypeInfo(concrete_arg.type_index);
				const TypeInfo* concrete_type_info = concrete_alias.terminal_type_info;
				if (!concrete_type_info || !is_struct_type(concrete_alias.type_index.category())) {
					FLASH_LOG(Templates, Trace, "  FAILED: pattern is template instantiation '", StringTable::getStringView(pattern_base),
							  "' but concrete is fundamental type");
					return false;
				}
				StringHandle concrete_base = concrete_type_info->isTemplateInstantiation()
												 ? concrete_type_info->baseTemplateName()
												 : concrete_type_info->name();
				if (pattern_base != concrete_base) {
					FLASH_LOG(Templates, Trace, "  FAILED: template base mismatch: pattern='", StringTable::getStringView(pattern_base), "' concrete='",
							  StringTable::getStringView(concrete_base), "'");
					return false;
				}
				FLASH_LOG(Templates, Trace, "  SUCCESS: template instantiation base matches '", StringTable::getStringView(pattern_base), "'");
				// Recursively match inner template args to deduce parameters.
				// Uses matchNestedArg which handles arbitrary nesting depth,
				// e.g., Pair<Pair<A,B>, Pair<C,D>> against pair<pair<int,float>, pair<double,bool>>.
				if (!matchInnerArgs( pattern_type_info->templateArgs(), concrete_type_info->templateArgs(), template_param_names, param_substitutions, 0)) {
					return false;
				}
				return true;
			}
		}

		// Find the template parameter name for this pattern arg
		// First, try to get the name from the pattern arg's type_index (for reused parameters)
		// For is_same<T, T>, both pattern args point to the same TypeInfo for T
		if (!is_direct_type_template_parameter) {
			FLASH_LOG(Templates, Trace, "  FAILED: dependent type pattern has no deducible parameter identity");
			return false;
		}
		StringHandle param_name = *pattern_parameter_name;
		FLASH_LOG(Templates, Trace, "  Found structured parameter name '", StringTable::getStringView(param_name), "'");

		// Check if we've already seen this parameter
		// For consistency checking, we need to compare the BASE TYPE only,
		// because Derived<T*, T> means both args bind to the same T, but with different modifiers
		auto it = param_substitutions.find(param_name);
		if (it != param_substitutions.end()) {
			// Parameter already bound - compare the freshly deduced binding, not the
			// raw concrete argument, so repeated uses like T* / T still agree on T
			// while mismatches like T / T against int / int* are rejected.
			TemplateTypeArg deduced_arg = deduceArgFromOrderedPattern(concrete_arg, pattern_arg);
			if (!(it->second == deduced_arg)) {
				FLASH_LOG(Templates, Trace, "  FAILED: Inconsistent substitution for parameter ", StringTable::getStringView(param_name));
				return false;
			}
			FLASH_LOG(Templates, Trace, "  SUCCESS: Reused parameter ", StringTable::getStringView(param_name), " - consistency check passed");
		} else {
			// Bind this parameter to the concrete type, stripping pattern qualifiers.
			TemplateTypeArg deduced_arg = deduceArgFromOrderedPattern(concrete_arg, pattern_arg);
			param_substitutions[param_name] = deduced_arg;
			FLASH_LOG(Templates, Trace, "  SUCCESS: Bound parameter ", StringTable::getStringView(param_name), " to concrete type (qualifiers stripped)");
		}
		return true;
	}

	bool matchesSfinaeCondition(std::span<const TemplateTypeArg> concrete_args) const {
		// SFINAE check: If this pattern has a SFINAE condition (e.g., void_t<typename T::type>),
		// verify that the condition is satisfied with the substituted types.
		// This enables proper void_t detection behavior.
		if (sfinae_condition.has_value()) {
			const SfinaeCondition& cond = *sfinae_condition;

			// Get the concrete type for the template parameter
			if (cond.template_param_index < concrete_args.size()) {
				const TemplateTypeArg& concrete_arg = concrete_args[cond.template_param_index];

				// Check if the concrete type has the required member type
				if (const TypeInfo* type_info = tryGetTypeInfo(concrete_arg.type_index)) {
					for (StringHandle member_name : cond.member_chain) {
						const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(type_info->type_index_);
						if (resolved_alias.terminal_type_info != nullptr) {
							type_info = resolved_alias.terminal_type_info;
						}

						StringHandle qualified_handle = gNamespaceRegistry.buildQualifiedIdentifier({
							type_info->name(),
							member_name
						});

						auto type_it = getTypesByNameMap().find(qualified_handle);
						if (type_it == getTypesByNameMap().end()) {
							FLASH_LOG(Templates, Trace, "SFINAE condition failed: ", StringTable::getStringView(qualified_handle), " does not exist");
							return false; // SFINAE failure - pattern doesn't match
						}
						type_info = type_it->second;
					}
					FLASH_LOG(Templates, Trace, "SFINAE condition passed: ", StringTable::getStringView(type_info->name()), " exists");
				} else {
					FLASH_LOG(Templates, Trace, "SFINAE condition failed: concrete argument has no member type scope");
					return false;
				}
			} else {
				FLASH_LOG(Templates, Trace, "SFINAE condition failed: missing concrete argument for checked template parameter");
				return false;
			}
		}

		return true;
	}


	bool matches(std::span<const TemplateTypeArg> concrete_args,
		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>>& substitutions) const {
		std::vector<TemplateBinding> bindings;
		return matches(concrete_args, substitutions, bindings);
	}

	bool matches(std::span<const TemplateTypeArg> concrete_args,
		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>>& substitutions, std::vector<TemplateBinding>& bindings) const {
		return matches(concrete_args, substitutions, bindings, SignatureMatchMode::Argument);
	}

	bool matches(std::span<const TemplateTypeArg> concrete_args,
		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>>& substitutions,
		std::vector<TemplateBinding>& bindings, SignatureMatchMode mode) const {
		substitutions.clear();
		bindings.clear();
		const auto& names = getTemplateParamNames();
		std::vector<TemplateBinding> deduced_bindings;
		std::vector<uint8_t> bound_packs(template_params.size(), 0);
		deduced_bindings.reserve(template_params.size());
		for (const TemplateParameterNode& parameter : template_params) {
			TemplateBinding binding;
			binding.name = parameter.nameHandle();
			binding.kind = parameter.kind();
			binding.is_pack = parameter.is_variadic();
			deduced_bindings.push_back(std::move(binding));
		}
		const auto parameter_index = [&](StringHandle name) {
			for (size_t index = 0; index < template_params.size(); ++index) {
				if (template_params[index].nameHandle() == name) return index;
			}
			return template_params.size();
		};
		const auto bind_pack = [&](size_t index, std::span<const TemplateTypeArg> arguments) {
			TemplateBinding& binding = deduced_bindings[index];
			if (bound_packs[index]) return std::ranges::equal(binding.args, arguments);
			binding.args.assign(arguments.begin(), arguments.end());
			bound_packs[index] = 1;
			return true;
		};
		// Structural matching already checked template identities. Recover each inner
		// trailing pack as a complete group, rather than a representative scalar.
		const auto bind_inner_packs = [&](const TemplateTypeArg& pattern, const TemplateTypeArg& concrete) {
			struct ArgumentPair { const TypeInfo* pattern; const TypeInfo* concrete; };
			std::vector<ArgumentPair> worklist;
			const TypeInfo* pattern_info = tryGetTypeInfo(pattern.type_index);
			const TypeInfo* concrete_info = resolveAliasTypeInfo(concrete.type_index).terminal_type_info;
			if (pattern_info != nullptr && pattern_info->isTemplateInstantiation() && concrete_info != nullptr) {
				worklist.push_back({pattern_info, concrete_info});
			}
			while (!worklist.empty()) {
				const ArgumentPair pair = worklist.back();
				worklist.pop_back();
				const auto& pattern_arguments = pair.pattern->templateArgs();
				const auto& concrete_arguments = pair.concrete->templateArgs();
				for (size_t index = 0; index < pattern_arguments.size(); ++index) {
					const auto& argument = pattern_arguments[index];
					const auto name = getPatternParameterName(argument, names);
					if (argument.is_pack && name.has_value()) {
						const size_t pack_index = parameter_index(*name);
						if (pack_index == template_params.size() || !template_params[pack_index].is_variadic() ||
							index + 1 != pattern_arguments.size() || index > concrete_arguments.size()) return false;
						std::vector<TemplateTypeArg> arguments;
						for (size_t element = index; element < concrete_arguments.size(); ++element) {
							arguments.push_back(deduceArgFromPattern(toTemplateTypeArg(concrete_arguments[element]), toTemplateTypeArg(argument)));
						}
						if (!bind_pack(pack_index, arguments)) return false;
						break;
					}
					if (index >= concrete_arguments.size()) return false;
					const TypeInfo* nested_pattern = tryGetTypeInfo(argument.type_index);
					const TypeInfo* nested_concrete = resolveAliasTypeInfo(concrete_arguments[index].type_index).terminal_type_info;
					if (nested_pattern != nullptr && nested_pattern->isTemplateInstantiation() && nested_concrete != nullptr) {
						worklist.push_back({nested_pattern, nested_concrete});
					}
				}
			}
			return true;
		};
		std::vector<TemplateBinding> signature_packs;
		const auto match_and_bind_argument = [&](const TemplateTypeArg& pattern, const TemplateTypeArg& concrete, auto& scalar_deductions) {
			signature_packs.clear();
			if (!matchArgument(pattern, concrete, names, scalar_deductions, template_params, signature_packs, mode) || !bind_inner_packs(pattern, concrete)) {
				return false;
			}
			for (const TemplateBinding& pack : signature_packs) {
				const size_t index = parameter_index(pack.name);
				if (index == template_params.size() || !template_params[index].is_variadic() || !bind_pack(index, pack.args)) {
					return false;
				}
			}
			return true;
		};
		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>> scalar_deductions;
		size_t concrete_index = 0;
		for (size_t pattern_index = 0; pattern_index < pattern_args.size(); ++pattern_index) {
			const TemplateTypeArg& pattern = pattern_args[pattern_index];
			if (!pattern.is_pack) {
				if (concrete_index == concrete_args.size() || !match_and_bind_argument(pattern, concrete_args[concrete_index], scalar_deductions)) {
					return false;
				}
				++concrete_index;
				continue;
			}
			if (pattern_index + 1 != pattern_args.size()) return false;
			std::vector<size_t> current_packs;
			const auto lookup_pack = [&](StringHandle name) -> std::optional<std::span<const TemplateTypeArg>> {
				const size_t index = parameter_index(name);
				if (index == template_params.size() || !template_params[index].is_variadic()) return std::nullopt;
				return std::span<const TemplateTypeArg>{};
			};
			const auto visit_pack = [&](StringHandle name, TemplatePackReferenceScope scope, std::span<const TemplateTypeArg>) {
				if (scope != TemplatePackReferenceScope::Current) return;
				const size_t index = parameter_index(name);
				if (std::ranges::find(current_packs, index) == current_packs.end()) current_packs.push_back(index);
			};
			if (const TypeInfo* pattern_info = tryGetTypeInfo(pattern.type_index); pattern_info != nullptr && pattern_info->isTemplateInstantiation()) {
				scanTemplateTypePackReferences(*pattern_info, lookup_pack, visit_pack);
			} else if (const auto name = getPatternParameterName(pattern, names); name.has_value() && lookup_pack(*name).has_value()) {
				visit_pack(*name, TemplatePackReferenceScope::Current, {});
			}
			if (current_packs.empty()) return false;
			std::vector<std::vector<TemplateTypeArg>> expanded_packs(current_packs.size());
			for (; concrete_index < concrete_args.size(); ++concrete_index) {
				auto element_deductions = scalar_deductions;
				for (const TemplateBinding& binding : deduced_bindings) {
					if (binding.is_pack) element_deductions.erase(binding.name);
				}
				if (!match_and_bind_argument(pattern, concrete_args[concrete_index], element_deductions)) {
					return false;
				}
				for (size_t index = 0; index < current_packs.size(); ++index) {
					const auto element = element_deductions.find(template_params[current_packs[index]].nameHandle());
					if (element == element_deductions.end()) return false;
					expanded_packs[index].push_back(element->second);
					expanded_packs[index].back().is_pack = false;
				}
				for (const auto& [name, argument] : element_deductions) {
					const size_t index = parameter_index(name);
					if (index < template_params.size() && !template_params[index].is_variadic() && !recordDeduction(name, argument, scalar_deductions)) return false;
				}
			}
			for (size_t index = 0; index < current_packs.size(); ++index) {
				if (!bind_pack(current_packs[index], expanded_packs[index])) return false;
			}
		}
		if (concrete_index != concrete_args.size() || !matchesSfinaeCondition(concrete_args)) return false;
		for (TemplateBinding& binding : deduced_bindings) {
			if (!binding.is_pack) {
				const auto scalar = scalar_deductions.find(binding.name);
				if (scalar == scalar_deductions.end()) return false;
				binding.args.push_back(scalar->second);
			}
			if (!binding.args.empty()) substitutions.emplace(binding.name, binding.args.front());
		}
		bindings = std::move(deduced_bindings);
		return true;
	}

	const FunctionSignature* callableSignatureForPackOrdering() const {
		if (pattern_args.size() != 1 || pattern_args.front().is_pack || sfinae_condition.has_value() ||
			requires_clause.has_value() || std::ranges::any_of(template_params, [](const TemplateParameterNode& parameter) {
				return parameter.has_concept_constraint();
			})) {
			return nullptr;
		}
		const FunctionSignature* signature = pattern_args.front().functionSignatureOrNull();
		return signature != nullptr && signature->hasStructuredTypes() ? signature : nullptr;
	}

	enum class CallablePackOrdering : uint8_t {
		Unsupported,
		LessSpecialized,
		MoreSpecialized,
		Equivalent,
		Incomparable,
	};

	// [temp.class.order] orders callable class partials by deduction in both
	// directions. A pattern that matches only a subset of the other pattern's
	// signatures wins even when both accept the concrete (possibly empty) pack.
	CallablePackOrdering compareCallablePackOrdering(const TemplatePattern& other) const {
		const FunctionSignature* first = callableSignatureForPackOrdering();
		const FunctionSignature* second = other.callableSignatureForPackOrdering();
		if (first == nullptr || second == nullptr || (trailingSignaturePack(*first) == nullptr && trailingSignaturePack(*second) == nullptr)) {
			return CallablePackOrdering::Unsupported;
		}

		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>> substitutions;
		std::vector<TemplateBinding> bindings;
		const bool other_accepts_first = other.matches(pattern_args, substitutions, bindings, SignatureMatchMode::PartialOrdering);
		const bool first_accepts_other = matches(other.pattern_args, substitutions, bindings, SignatureMatchMode::PartialOrdering);
		if (other_accepts_first == first_accepts_other) {
			return other_accepts_first ? CallablePackOrdering::Equivalent : CallablePackOrdering::Incomparable;
		}
		return other_accepts_first ? CallablePackOrdering::MoreSpecialized : CallablePackOrdering::LessSpecialized;
	}

	// Calculate specificity score (higher = more specialized)
	// T = 0, T& = 1, T* = 1, const T = 1, const T& = 2, T[N] = 2, T[] = 1, etc.
	int specificity() const {
		int score = 0;

		// Use cached hash set of template parameter names for O(1) lookup
		const auto& template_param_names = getTemplateParamNames();

		// Helper: recursively compute the specificity contribution of a single inner template arg.
		// A dependent type param (like T) contributes 0; a concrete type (like int) contributes 1;
		// a nested template instantiation (like Pair<A,B>) contributes 2 + args + recursion,
		// reflecting the structural constraint it imposes.
		auto innerArgScore = [&](const TypeInfo::TemplateArgInfo& inner_arg, auto& self, int depth = 0) -> int {
			if (depth >= MAX_NESTED_ARG_DEPTH) {
				return 0; // Depth limit reached; stop adding specificity
			}
			if (!inner_arg.is_value &&
				(is_struct_type(inner_arg.category()) || inner_arg.category() == TypeCategory::Invalid)) {
				if (const TypeInfo* inner_ti = tryGetTypeInfo(inner_arg.type_index)) {
					if (inner_ti->isTemplateInstantiation()) {
						// Nested template instantiation: structural constraint adds specificity.
						// e.g., Pair<A,B> is more specific than a bare T.
						int nested = 2 + static_cast<int>(inner_ti->templateArgs().size());
						for (const auto& nested_arg : inner_ti->templateArgs()) {
							nested += self(nested_arg, self, depth + 1);
						}
						return nested;
					}
					// Simple template parameter name → dependent, no extra specificity
					StringHandle iname = inner_ti->name();
					if (iname.isValid() && template_param_names.count(iname)) {
						return 0;
					}
				} else if (inner_arg.dependent_name.isValid() &&
						   template_param_names.count(inner_arg.dependent_name)) {
					return 0; // dependent name
				}
				return 1; // concrete UserDefined/Struct type
			}
			if (inner_arg.is_value && inner_arg.dependent_name.isValid() &&
				template_param_names.count(inner_arg.dependent_name)) {
				return 0; // dependent non-type param
			}
			if (inner_arg.is_value) {
				return 1; // concrete non-type value
			}
			// Fundamental (non-UserDefined, non-value) concrete type
			return 1;
		};

		for (const auto& arg : pattern_args) {
			// Base score: any pattern parameter = 0

			// Template instantiation pattern (e.g., pair<T,U> or Pair<Pair<A,B>,Pair<C,D>>) is more specific than bare T
			if (is_struct_type(arg.category()) || arg.category() == TypeCategory::Invalid) {
				if (const TypeInfo* ti = tryGetTypeInfo(arg.type_index)) {
					if (ti->isTemplateInstantiation()) {
						score += 2 + static_cast<int>(ti->templateArgs().size());
						// Each inner arg contributes to specificity, including nested instantiations
						for (const auto& inner_arg : ti->templateArgs()) {
							score += innerArgScore(inner_arg, innerArgScore);
						}
					}
				}
			}

			// Pointer modifier adds specificity (T* is more specific than T)
			score += arg.pointer_depth; // T* = +1, T** = +2, etc.

			if (arg.is_lvalue_reference()) {
				score += 1; // T& is more specific than T
			}
			if (arg.is_rvalue_reference()) {
				score += 1; // T&& is more specific than T
			}

			// Array modifiers add specificity
			if (arg.is_array) {
				if (arg.array_size().has_value()) {
					// SIZE_MAX indicates "array with size expression but value unknown" (like T[N])
					// Concrete sizes (like T[3]) and template parameter sizes (like T[N]) both get score of 2
					score += 2; // T[N] or T[3] is more specific than T[]
				} else {
					score += 1; // T[] is more specific than T
				}
			}

			// CV-qualifiers add specificity
			if ((static_cast<uint8_t>(arg.cv_qualifier) & static_cast<uint8_t>(CVQualifier::Const)) != 0) {
				score += 1; // const T is more specific than T
			}
			if ((static_cast<uint8_t>(arg.cv_qualifier) & static_cast<uint8_t>(CVQualifier::Volatile)) != 0) {
				score += 1; // volatile T is more specific than T
			}
			// [temp.func.order]/1: a fixed function parameter is more specialized
			// than a parameter pack, which contributes no fixed constraint.
			if (arg.hasFunctionSignature()) {
				for (const FunctionType& parameter : arg.functionSignature().parameter_types()) {
					if (!parameter.is_pack_expansion) {
						++score;
					}
				}
			}
		}

		return score;
	}
};

// Key for template specializations
struct SpecializationKey {
	StringHandle template_name;
	TemplateArgumentVector template_args;

	bool operator==(const SpecializationKey& other) const {
		return template_name == other.template_name && template_args == other.template_args;
	}
};

// Hash function for SpecializationKey
struct SpecializationKeyHash {
	size_t operator()(const SpecializationKey& key) const {
		size_t hash = StringHandleHash{}(key.template_name);
		TemplateTypeArgHash arg_hasher;
		for (const auto& arg : key.template_args) {
			hash ^= arg_hasher(arg) + 0x9e3779b9 + (hash << 6) + (hash >> 2);
		}
		return hash;
	}
};

// Template registry - stores template declarations and manages instantiations
