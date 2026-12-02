#pragma once

#include "AstNodeTypes.h"
#include "CanonicalIdentityCompare.h"
#include "TemplateConstraintSubsumption.h"
#include "TemplateRegistry_Types.h"
#include "TemplateTypes.h"

#include <algorithm>
#include <optional>
#include <ranges>
#include <vector>

// Structural signature shape for free function-template TemplateDeclId keys.
// Distinguishes overloads without using source location. Template parameter
// spellings still participate via type-specifier tokens (same as existing
// instantiation shape checks); forward→definition merges rely on registry
// replace preserving TemplateDeclId when parameter names change.
//
// The compare is canonical-first: two specifiers that both publish a canonical
// identity compare by that identity, so aliases and equivalent declarator
// spellings keep matching. The flat fields below still decide the shapes with no
// publishable identity (unresolved template parameters, pre-deduction auto,
// opaque nominal indexes).

inline bool sameTypeSpecifierShape(const TypeSpecifierNode& lhs, const TypeSpecifierNode& rhs) {
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	const FlashCpp::CanonicalIdentityVerdict verdict = FlashCpp::canonicalTypeIdentityVerdict(table, lhs, rhs, FlashCpp::CanonicalIdentityMode::Exact);
	if (verdict != FlashCpp::CanonicalIdentityVerdict::Unpublished) {
		return verdict == FlashCpp::CanonicalIdentityVerdict::Identical;
	}
	if (lhs.category() != rhs.category() ||
		lhs.cv_qualifier() != rhs.cv_qualifier() ||
		lhs.reference_qualifier() != rhs.reference_qualifier() ||
		!lhs.has_same_pointer_shape(rhs) ||
		!lhs.has_same_ordered_declarator(rhs) ||
		lhs.is_array() != rhs.is_array()) {
		return false;
	}
	if (!std::ranges::equal(lhs.array_dimensions(), rhs.array_dimensions())) {
		return false;
	}
	if (lhs.has_function_signature() != rhs.has_function_signature()) {
		return false;
	}
	if (lhs.has_function_signature()) {
		const FunctionSignature& lhs_sig = lhs.function_signature();
		const FunctionSignature& rhs_sig = rhs.function_signature();
		if (!FlashCpp::equalFunctionSignatureIdentity(lhs_sig, rhs_sig)) {
			return false;
		}
	}
	TypeIndex lhs_type_index = lhs.type_index();
	TypeIndex rhs_type_index = rhs.type_index();
	if (lhs_type_index.needsTypeIndex() != rhs_type_index.needsTypeIndex()) {
		return false;
	}
	if (lhs_type_index.needsTypeIndex() && rhs_type_index.needsTypeIndex() &&
		lhs_type_index != rhs_type_index &&
		lhs.token().value() != rhs.token().value()) {
		return false;
	}
	return true;
}

// Default template arguments are not part of a function template's signature,
// and a later declaration or a definition may omit them. When both spellings
// publish a type default, compare those types so different defaults cannot make
// two distinct declarations look like one template. Non-type default
// expressions do not participate in signature identity.
inline bool templateParameterDefaultsHaveMatchingShape(const TemplateParameterNode& lhs, const TemplateParameterNode& rhs) {
	if (!lhs.has_default() || !rhs.has_default()) {
		return true;
	}
	const ASTNode lhs_default = lhs.default_value();
	const ASTNode rhs_default = rhs.default_value();
	if (lhs_default.is<TypeSpecifierNode>() != rhs_default.is<TypeSpecifierNode>()) {
		return false;
	}
	if (!lhs_default.is<TypeSpecifierNode>()) {
		return true;
	}
	return sameTypeSpecifierShape(lhs_default.as<TypeSpecifierNode>(), rhs_default.as<TypeSpecifierNode>());
}

template <typename LeftParamContainer, typename RightParamContainer> inline bool templateParameterListsHaveMatchingDefaults(const LeftParamContainer& lhs,
	const RightParamContainer& rhs) {
	auto same_defaults = [&](const auto& self, const auto& lhs_params, const auto& rhs_params) -> bool {
		if (lhs_params.size() != rhs_params.size()) {
			return false;
		}
		for (size_t i = 0; i < lhs_params.size(); ++i) {
			const TemplateParameterNode* lhs_param_ptr = tryGetTemplateParameterNode(lhs_params[i]);
			const TemplateParameterNode* rhs_param_ptr = tryGetTemplateParameterNode(rhs_params[i]);
			if (lhs_param_ptr == nullptr || rhs_param_ptr == nullptr) {
				return false;
			}
			if (!templateParameterDefaultsHaveMatchingShape(*lhs_param_ptr, *rhs_param_ptr)) {
				return false;
			}
			if (lhs_param_ptr->kind() == TemplateParameterKind::Template &&
				!self(self, lhs_param_ptr->nested_parameters(), rhs_param_ptr->nested_parameters())) {
				return false;
			}
		}
		return true;
	};
	return same_defaults(same_defaults, lhs, rhs);
}

template <typename LeftParamContainer, typename RightParamContainer> inline bool templateParameterListsHaveMatchingShape(const LeftParamContainer& lhs,
	const RightParamContainer& rhs) {
	auto same_shape = [&](const auto& self, const auto& lhs_params, const auto& rhs_params) -> bool {
		if (lhs_params.size() != rhs_params.size()) {
			return false;
		}
		for (size_t i = 0; i < lhs_params.size(); ++i) {
			const TemplateParameterNode* lhs_param_ptr = tryGetTemplateParameterNode(lhs_params[i]);
			const TemplateParameterNode* rhs_param_ptr = tryGetTemplateParameterNode(rhs_params[i]);
			if (lhs_param_ptr == nullptr || rhs_param_ptr == nullptr) {
				return false;
			}
			const TemplateParameterNode& lhs_param = *lhs_param_ptr;
			const TemplateParameterNode& rhs_param = *rhs_param_ptr;
			if (lhs_param.kind() != rhs_param.kind() ||
				lhs_param.is_variadic() != rhs_param.is_variadic() ||
				lhs_param.has_concept_constraint() != rhs_param.has_concept_constraint()) {
				return false;
			}
			if (lhs_param.kind() == TemplateParameterKind::Template &&
				!self(self, lhs_param.nested_parameters(), rhs_param.nested_parameters())) {
				return false;
			}
			if (lhs_param.kind() == TemplateParameterKind::NonType) {
				if (lhs_param.has_type() != rhs_param.has_type()) {
					return false;
				}
				if (lhs_param.has_type()) {
					if (!sameTypeSpecifierShape(
							   lhs_param.type_specifier_node(),
							   rhs_param.type_specifier_node())) {
						return false;
					}
				}
			}
		}
		return true;
	};
	return same_shape(same_shape, lhs, rhs);
}

enum class SignatureTypeMatchMode {
	AllowStructuralFallback,
	RequireCanonicalIdentity,
};

inline bool functionDeclarationsHaveMatchingShape(const FunctionDeclarationNode& lhs, const FunctionDeclarationNode& rhs, SignatureTypeMatchMode type_mode) {
	if (lhs.parameter_nodes().size() != rhs.parameter_nodes().size() ||
		lhs.is_variadic() != rhs.is_variadic() ||
		lhs.is_const_member_function() != rhs.is_const_member_function() ||
		lhs.is_volatile_member_function() != rhs.is_volatile_member_function() ||
		lhs.function_reference_qualifier() != rhs.function_reference_qualifier() ||
		lhs.is_noexcept() != rhs.is_noexcept() ||
		lhs.calling_convention() != rhs.calling_convention() ||
		lhs.linkage() != rhs.linkage()) {
		return false;
	}
	const auto sameSignatureType = [&](const TypeSpecifierNode& left, const TypeSpecifierNode& right) {
		if (type_mode == SignatureTypeMatchMode::AllowStructuralFallback) {
			return sameTypeSpecifierShape(left, right);
		}
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		return FlashCpp::canonicalTypeIdentityVerdict(table, left, right, FlashCpp::CanonicalIdentityMode::Exact) ==
			FlashCpp::CanonicalIdentityVerdict::Identical;
	};
	if (!sameSignatureType(
			lhs.decl_node().type_specifier_node(),
			rhs.decl_node().type_specifier_node())) {
		return false;
	}
	for (size_t i = 0; i < lhs.parameter_nodes().size(); ++i) {
		if (!lhs.parameter_nodes()[i].is<DeclarationNode>() ||
			!rhs.parameter_nodes()[i].is<DeclarationNode>()) {
			return false;
		}
		const DeclarationNode& lhs_param = lhs.parameter_nodes()[i].as<DeclarationNode>();
		const DeclarationNode& rhs_param = rhs.parameter_nodes()[i].as<DeclarationNode>();
		if (lhs_param.is_parameter_pack() != rhs_param.is_parameter_pack() ||
			!sameSignatureType(
				lhs_param.type_specifier_node(),
				rhs_param.type_specifier_node())) {
			return false;
		}
	}
	return true;
}

inline bool primaryFunctionTemplatesHaveMatchingSignature(const TemplateFunctionDeclarationNode& lhs, const TemplateFunctionDeclarationNode& rhs,
	SignatureTypeMatchMode type_mode) {
	return templateParameterListsHaveMatchingShape(lhs.template_parameters(), rhs.template_parameters()) &&
		templateParameterListsHaveMatchingDefaults(lhs.template_parameters(), rhs.template_parameters()) &&
		functionDeclarationsHaveMatchingShape(lhs.function_decl_node(), rhs.function_decl_node(), type_mode);
}

// Canonical function-template patterns import a function-parameter pack only
// when they also know which template parameter it expands. Report that index
// for a single Type pack; more than one pack, a non-Type pack, or a pack mixed
// with a non-type parameter stays unsupported so callers fail closed.
enum class FunctionTemplatePackShape : uint8_t {
	NoPack,
	SingleTypePack,
	Unsupported,
};

struct FunctionTemplatePackInfo {
	FunctionTemplatePackShape shape = FunctionTemplatePackShape::Unsupported;
	uint32_t type_pack_index = 0;
};

inline FunctionTemplatePackInfo functionTemplatePackInfo(const TemplateFunctionDeclarationNode& template_decl) {
	FunctionTemplatePackInfo info;
	bool saw_pack = false;
	bool saw_non_type_parameter = false;
	for (size_t index = 0; index < template_decl.template_parameters().size(); ++index) {
		const TemplateParameterNode& parameter = template_decl.template_parameters()[index];
		if (parameter.kind() == TemplateParameterKind::NonType) {
			saw_non_type_parameter = true;
		}
		if (parameter.kind() != TemplateParameterKind::Type && parameter.kind() != TemplateParameterKind::NonType) {
			return info;
		}
		if (!parameter.is_variadic()) {
			continue;
		}
		if (saw_pack || parameter.kind() != TemplateParameterKind::Type) {
			return info;
		}
		saw_pack = true;
		info.type_pack_index = static_cast<uint32_t>(index);
	}
	if (saw_pack && saw_non_type_parameter) {
		return info;
	}
	info.shape = saw_pack ? FunctionTemplatePackShape::SingleTypePack : FunctionTemplatePackShape::NoPack;
	return info;
}

// A function template spelling is constrained when it has a trailing
// requires-clause or any of its own template parameters carries a concept
// constraint.
inline bool functionTemplateHasConstraints(const TemplateFunctionDeclarationNode& template_decl) {
	if (template_decl.has_requires_clause()) {
		return true;
	}
	for (const TemplateParameterNode& parameter : template_decl.template_parameters()) {
		if (parameter.has_concept_constraint()) {
			return true;
		}
	}
	return false;
}

// Redeclarations of one function template must carry equivalent constraints.
// Unconstrained spellings are equivalent; a constrained and an unconstrained
// spelling never are. A constrained pair whose formulas cannot be built stays
// distinct rather than guessing.
inline bool functionTemplateConstraintsAreEquivalent(const TemplateFunctionDeclarationNode& lhs, const TemplateFunctionDeclarationNode& rhs) {
	const bool lhs_constrained = functionTemplateHasConstraints(lhs);
	const bool rhs_constrained = functionTemplateHasConstraints(rhs);
	if (!lhs_constrained && !rhs_constrained) {
		return true;
	}
	if (lhs_constrained != rhs_constrained) {
		return false;
	}
	const FlashCpp::detail::ConstraintSubsumptionOrdering ordering = FlashCpp::detail::compareMemberTemplateConstraints(
		requireFrontendContext().canonicalTypes(), lhs, rhs);
	return ordering == FlashCpp::detail::ConstraintSubsumptionOrdering::Equivalent;
}

// Apply one head's positional identities to its type references in the
// signature. Own function heads also stamp references within their parameters.
inline void applyFunctionTemplateParameterStamps(FunctionDeclarationNode& function_decl, std::span<const TemplateParameterNode> template_parameters,
	TemplateDeclId template_decl_id, TemplateParameterVector* own_template_parameters) {
	const auto matchingParameterIndex = [&](StringHandle name, TypeIndex type) -> std::optional<uint32_t> {
		for (uint32_t index = 0; index < template_parameters.size(); ++index) {
			const TemplateParameterNode& parameter = template_parameters[index];
			if (parameter.kind() != TemplateParameterKind::Type) {
				continue;
			}
			// In-class signatures can retain only the legacy type registration for a
			// class parameter. Its slot still identifies the parameter that introduced it.
			const bool legacy_class_parameter = own_template_parameters == nullptr && !name.isValid() &&
				type.is_valid() && type == parameter.registered_type_index();
			if (legacy_class_parameter || (name.isValid() && name == parameter.nameHandle())) {
				return index;
			}
		}
		return std::nullopt;
	};
	const auto stampFunctionType = [&](FunctionType& function_type) {
		if (!template_decl_id) {
			if (function_type.template_parameter_decl) {
				function_type.template_parameter_decl = {};
				function_type.template_parameter_index = 0;
			}
			return;
		}
		if (const auto index = matchingParameterIndex(function_type.template_parameter_name, function_type.type_index)) {
			function_type.template_parameter_name = template_parameters[*index].nameHandle();
			function_type.template_parameter_decl = template_decl_id;
			function_type.template_parameter_index = *index;
		}
	};
	const auto stampFunctionSignature = [&](FunctionSignature& root_signature) {
		std::vector<FunctionSignature*> pending_signatures{&root_signature};
		while (!pending_signatures.empty()) {
			FunctionSignature& signature = *pending_signatures.back();
			pending_signatures.pop_back();
			const auto stampCallableType = [&](FunctionType& function_type) {
				stampFunctionType(function_type);
				if (function_type.callable_signature) {
					function_type.callable_signature = allocatePersistentFunctionSignature(*function_type.callable_signature);
					pending_signatures.push_back(function_type.callable_signature);
				}
			};
			if (signature.hasStructuredTypes()) {
				signature.updateReturnType(stampCallableType);
				signature.updateParameterTypes([&](OverloadVector<FunctionType, 4>& parameter_types) {
					for (FunctionType& parameter_type : parameter_types) {
						stampCallableType(parameter_type);
					}
				});
			}
		}
	};
	const auto stampTypeSpecifier = [&](TypeSpecifierNode& root_type) {
		std::vector<TypeSpecifierNode*> pending_types{&root_type};
		while (!pending_types.empty()) {
			TypeSpecifierNode& type_spec = *pending_types.back();
			pending_types.pop_back();
			if (!template_decl_id) {
				if (type_spec.has_template_parameter_decl()) {
					type_spec.clear_template_parameter_decl();
				}
			} else if (const auto index = matchingParameterIndex(type_spec.template_parameter_name(), type_spec.type_index())) {
				type_spec.set_template_parameter_identity(template_parameters[*index].nameHandle());
				type_spec.set_template_parameter_decl(template_decl_id, *index);
			}
			if (type_spec.has_function_signature()) {
				FunctionSignature signature = type_spec.function_signature();
				stampFunctionSignature(signature);
				type_spec.set_function_signature(signature);
			}
			if (type_spec.has_template_specialization()) {
				for (size_t index = 0; index < type_spec.specialization_arg_count(); ++index) {
					if (type_spec.specialization_arg_is_type(index)) {
						pending_types.push_back(&type_spec.specialization_arg_type(index));
					}
				}
			}
		}
	};
	stampTypeSpecifier(function_decl.decl_node().type_specifier_node());
	for (ASTNode& parameter_node : function_decl.parameter_nodes()) {
		if (parameter_node.is<DeclarationNode>()) {
			stampTypeSpecifier(parameter_node.as<DeclarationNode>().type_specifier_node());
		}
	}
	// A non-type parameter type or a default type can also name a Type parameter
	// of this same function template; those specifiers participate in the
	// template parameter shape comparison just like signature specifiers.
	if (own_template_parameters != nullptr) {
		for (TemplateParameterNode& parameter : *own_template_parameters) {
			if (parameter.has_type()) {
				stampTypeSpecifier(parameter.type_specifier_node());
			}
			if (parameter.has_default()) {
				ASTNode default_value = parameter.default_value();
				if (default_value.is<TypeSpecifierNode>()) {
					stampTypeSpecifier(default_value.as<TypeSpecifierNode>());
				}
			}
		}
	}
}

// Stamp specifiers that name a Type parameter of this function template with
// template_decl_id and the parameter's position. Publication calls this with the
// function's own id. Redeclaration probing calls it with a candidate's id,
// because a member definition parsed inside a class template can still carry
// the enclosing template's provisional stamp on its own parameters.
inline void stampFunctionTemplateOwnParameters(TemplateFunctionDeclarationNode& template_decl, TemplateDeclId template_decl_id) {
	if (!template_decl_id) {
		return;
	}
	auto& parameters = template_decl.template_parameters();
	applyFunctionTemplateParameterStamps(template_decl.function_decl_node(), parameters, template_decl_id, &parameters);
}

// An out-of-line declarator can refer to parameters from each enclosing head.
// Rebind the types belonging to one head using the corresponding declaration.
inline void stampFunctionSignatureTemplateParameters(std::span<const TemplateParameterNode> template_parameters, FunctionDeclarationNode& function_decl,
	TemplateDeclId template_decl_id) {
	if (!template_decl_id) {
		return;
	}
	applyFunctionTemplateParameterStamps(function_decl, template_parameters, template_decl_id, nullptr);
}

inline void clearFunctionTemplateOwnParameterStamps(FunctionDeclarationNode& function_decl) {
	applyFunctionTemplateParameterStamps(function_decl, {}, TemplateDeclId{}, nullptr);
}

// An out-of-line member function template definition redeclares the matching
// in-class member template declaration. Matching uses the same structural rule
// as in-class redeclarations: the resolved owner's member list, the simple name,
// the own template parameter shape (arity, kind, packs, concept constraints),
// the function signature shape (parameter count/types/packs, return type, cv,
// noexcept, calling convention), and equivalent constraints, including a
// trailing requires-clause. A missing owner or declaration leaves the definition
// without a TemplateDeclId, so instantiation keeps its first-use behaviour
// instead of guessing an identity.
inline const TemplateFunctionDeclarationNode* resolveOutOfLineMemberTemplateDeclaration(const StructDeclarationNode* owner,
	StringHandle simple_name, TemplateParameterVector& own_template_parameters, FunctionDeclarationNode& definition,
	bool definition_has_requires_clause, const std::optional<ASTNode>& requires_clause, SignatureTypeMatchMode type_mode) {
	if (owner == nullptr || !simple_name.isValid() || own_template_parameters.empty()) {
		return nullptr;
	}
	// A clause that was present but could not be parsed has no formula to compare.
	// Never treat it as an unconstrained definition that matches a declaration.
	if (definition_has_requires_clause && !requires_clause.has_value()) {
		return nullptr;
	}
	TemplateFunctionDeclarationNode probe(own_template_parameters, ASTNode(&definition), requires_clause);
	for (const StructMemberFunctionDecl& candidate : owner->member_functions()) {
		if (!candidate.function_declaration.is<TemplateFunctionDeclarationNode>()) {
			continue;
		}
		const TemplateFunctionDeclarationNode& sibling = candidate.function_declaration.as<TemplateFunctionDeclarationNode>();
		if (!sibling.has_template_decl_id() || sibling.function_decl_node().decl_node().identifier_token().handle() != simple_name) {
			continue;
		}
		// The definition's own type parameters carry no published identity yet.
		// Probe with the candidate's id so both sides compare with the same
		// positional identity, exactly like an in-class redeclaration probe.
		stampFunctionTemplateOwnParameters(probe, sibling.template_decl_id());
		// Constraint formulas map stamped parameter references through the
		// probe's own declaration id, so use the candidate's id on both sides.
		probe.set_template_decl_id(sibling.template_decl_id());
		if (primaryFunctionTemplatesHaveMatchingSignature(probe, sibling, type_mode) && functionTemplateConstraintsAreEquivalent(probe, sibling)) {
			applyFunctionTemplateParameterStamps(definition, own_template_parameters, sibling.template_decl_id(), &own_template_parameters);
			return &sibling;
		}
	}
	// A failed probe must not leave another declaration's identity on this node.
	clearFunctionTemplateOwnParameterStamps(definition);
	return nullptr;
}
