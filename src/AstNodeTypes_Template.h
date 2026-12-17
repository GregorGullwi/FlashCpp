#pragma once
struct TemplateEnvironmentSnapshotNode;
#include <algorithm>
#include <limits>
#include <ranges>
#include <span>
#include <type_traits>
#include "AstNodeTypes_DeclNodes.h"
#include "InlineVector.h"

// Defined after ExpressionNode is declared in AstNodeTypes.h.  Constructor
// initializer storage uses this narrow query to keep parser-owned pack
// surfaces in ParserDeferredBody until substitution has expanded them.
bool isTopLevelPackExpansionExpr(const ASTNode& arg);

// Template parameter kinds
enum class TemplateParameterKind {
	Type,	  // typename T or class T
	NonType,	 // int N, bool B, etc.
	Template	 // template<typename> class Container (template template parameter)
};

// Template parameter node - represents a single template parameter
class TemplateParameterNode {
public:
	TemplateParameterNode()
		: kind_(TemplateParameterKind::Type) {}

	// Type parameter: template<typename T> or template<class T>
	TemplateParameterNode(StringHandle name, Token token)
		: kind_(TemplateParameterKind::Type), name_(name), token_(token) {}

	// Non-type parameter: template<int N>
	TemplateParameterNode(StringHandle name, const TypeSpecifierNode& type_node, Token token)
		: kind_(TemplateParameterKind::NonType), name_(name), type_node_(type_node), token_(token) {}

	// Template template parameter: template<template<typename> class Container>
	TemplateParameterNode(StringHandle name, std::span<const TemplateParameterNode> nested_params, Token token)
		: kind_(TemplateParameterKind::Template), name_(name), token_(token) {
		nested_params_.reserve(nested_params.size());
		for (const TemplateParameterNode& nested_param : nested_params) {
			nested_params_.push_back(nested_param);
		}
	}
	TemplateParameterNode(StringHandle name, std::vector<TemplateParameterNode> nested_params, Token token)
		: kind_(TemplateParameterKind::Template), name_(name), nested_params_(std::move(nested_params)), token_(token) {}
	TemplateParameterNode(StringHandle name, std::vector<ASTNode> nested_params, Token token)
		: kind_(TemplateParameterKind::Template), name_(name), token_(token) {
		nested_params_.reserve(nested_params.size());
		for (const ASTNode& nested_param : nested_params) {
			if (nested_param.is<TemplateParameterNode>()) {
				nested_params_.push_back(nested_param.as<TemplateParameterNode>());
			}
		}
	}

	TemplateParameterKind kind() const { return kind_; }
	std::string_view name() const { return name_.view(); }
	StringHandle nameHandle() const { return name_; }
	Token token() const { return token_; }
	TypeIndex registered_type_index() const { return registered_type_index_; }
	void set_registered_type_index(TypeIndex type_index) {
		journalLegacyAstOwnerRewrite(*this);
		registered_type_index_ = type_index;
	}

	// For non-type parameters
	bool has_type() const { return type_node_.has_value(); }
	TypeSpecifierNode& type_specifier_node() {
		journalLegacyAstOwnerRewrite(*this);
		return type_node_.value();
	}
	const TypeSpecifierNode& type_specifier_node() const { return type_node_.value(); }

	// For template template parameters
	std::span<const TemplateParameterNode> nested_parameters() const { return nested_params_; }

	// For default arguments
	bool has_default() const { return default_value_.has_value(); }
	ASTNode default_value() const { return default_value_.value(); }
	void set_default_value(ASTNode value) {
		journalLegacyAstOwnerRewrite(*this);
		default_value_ = value;
	}

	// Lexer position for re-parsing dependent default type arguments during SFINAE
	bool has_default_value_position() const { return default_value_position_.has_value(); }
	SaveHandle default_value_position() const { return *default_value_position_; }
	void set_default_value_position(SaveHandle pos) {
		journalLegacyAstOwnerRewrite(*this);
		default_value_position_ = pos;
	}

	// For variadic templates (parameter packs)
	bool is_variadic() const { return is_variadic_; }
	void set_variadic(bool variadic) {
		journalLegacyAstOwnerRewrite(*this);
		is_variadic_ = variadic;
	}

	// For concept constraints (C++20)
	bool has_concept_constraint() const { return concept_constraint_.has_value(); }
	std::string_view concept_constraint() const { return concept_constraint_.value(); }
	void set_concept_constraint(std::string_view constraint) {
		journalLegacyAstOwnerRewrite(*this);
		concept_constraint_ = constraint;
	}

	// For concept template arguments (e.g., Concept<U> T stores {U})
	std::span<const ASTNode> concept_args() const { return concept_args_; }
	void set_concept_args(std::vector<ASTNode> args) {
		journalLegacyAstOwnerRewrite(*this);
		concept_args_ = std::move(args);
	}
	bool has_concept_args() const { return !concept_args_.empty(); }

private:
	TemplateParameterKind kind_;
	StringHandle name_;	// Points directly into source text from lexer token
	std::optional<TypeSpecifierNode> type_node_;  // For non-type parameters (e.g., int N)
	std::vector<TemplateParameterNode> nested_params_;	 // For template template parameters (nested template parameters)
	std::optional<ASTNode> default_value_;  // Default argument (e.g., typename T = int)
	std::optional<SaveHandle> default_value_position_;  // Lexer position for SFINAE re-parse of dependent defaults
	Token token_;  // For error reporting
	bool is_variadic_ = false;  // True for parameter packs (typename... Args)
	std::optional<std::string_view> concept_constraint_;	 // Concept name for constrained parameters (e.g., Addable T)
	std::vector<ASTNode> concept_args_;	// Template arguments for parameterized concepts (e.g., Concept<U> stores {U})
	TypeIndex registered_type_index_;
};

using TemplateParameterVector = FlashCpp::OutOfLineVector<TemplateParameterNode>;
using TemplateAstNodeVector = TemplateVector<ASTNode, 4>;

class TemplateFunctionDeclarationNode;

void journalTemplateFunctionDeclarationRewrite(TemplateFunctionDeclarationNode& node);

// Template function declaration node - represents a function template
class TemplateFunctionDeclarationNode {
public:
	TemplateFunctionDeclarationNode() = delete;
	TemplateFunctionDeclarationNode(TemplateParameterVector template_params, ASTNode function_decl,
									std::optional<ASTNode> requires_clause)
		: template_parameters_(std::move(template_params)),
		  function_declaration_(function_decl),
		  requires_clause_(requires_clause) {}
	const TemplateParameterVector& template_parameters() const { return template_parameters_; }
	TemplateParameterVector& template_parameters() {
		journalTemplateFunctionDeclarationRewrite(*this);
		return template_parameters_;
	}
	const ASTNode& function_declaration() const { return function_declaration_; }
	const std::optional<ASTNode>& requires_clause() const { return requires_clause_; }
	bool has_requires_clause() const { return requires_clause_.has_value(); }
	bool has_merged_requires_clauses() const { return has_merged_requires_clauses_; }
	void mark_merged_requires_clauses() {
		journalTemplateFunctionDeclarationRewrite(*this);
		has_merged_requires_clauses_ = true;
	}

	// Get the underlying FunctionDeclarationNode
	FunctionDeclarationNode& function_decl_node() {
		journalTemplateFunctionDeclarationRewrite(*this);
		return function_declaration_.as<FunctionDeclarationNode>();
	}
	const FunctionDeclarationNode& function_decl_node() const {
		return function_declaration_.as<FunctionDeclarationNode>();
	}

	TemplateDeclId template_decl_id() const { return template_decl_id_; }
	void set_template_decl_id(TemplateDeclId template_decl_id) {
		journalTemplateFunctionDeclarationRewrite(*this);
		template_decl_id_ = template_decl_id;
	}
	bool has_template_decl_id() const { return static_cast<bool>(template_decl_id_); }
	void clear_template_decl_id() {
		journalTemplateFunctionDeclarationRewrite(*this);
		template_decl_id_ = {};
	}

private:
	TemplateParameterVector template_parameters_;
	ASTNode function_declaration_;  // FunctionDeclarationNode
	std::optional<ASTNode> requires_clause_;	 // Optional RequiresClauseNode
	TemplateDeclId template_decl_id_;
	bool has_merged_requires_clauses_ : 1 = false;
};

// Helper functions to safely extract FunctionDeclarationNode from either
// FunctionDeclarationNode or TemplateFunctionDeclarationNode
// This is needed because many places store ASTNode that could be either type

/// Check if an ASTNode contains a function declaration (direct or template)
inline bool is_function_or_template_function(const ASTNode& node) {
	return node.is<FunctionDeclarationNode>() || node.is<TemplateFunctionDeclarationNode>();
}

/// Get the FunctionDeclarationNode from an ASTNode that is either a
/// FunctionDeclarationNode or TemplateFunctionDeclarationNode
/// Returns nullptr if the node is neither type
inline const FunctionDeclarationNode* get_function_decl_node(const ASTNode& node) {
	if (const FunctionDeclarationNode* direct = node.get_if<FunctionDeclarationNode>()) {
		return direct;
	}
	if (const TemplateFunctionDeclarationNode* tmpl = node.get_if<TemplateFunctionDeclarationNode>()) {
		return &tmpl->function_decl_node();
	}
	return nullptr;
}

inline const FunctionDeclarationNode* get_function_decl_node(
	const std::optional<ASTNode>& node) {
	if (!node.has_value()) {
		return nullptr;
	}
	return get_function_decl_node(*node);
}

/// Non-const version of get_function_decl_node
inline FunctionDeclarationNode* get_function_decl_node_mut(ASTNode& node) {
	if (FunctionDeclarationNode* direct = node.get_if<FunctionDeclarationNode>()) {
		return direct;
	}
	if (TemplateFunctionDeclarationNode* tmpl = node.get_if<TemplateFunctionDeclarationNode>()) {
		return &tmpl->function_decl_node();
	}
	return nullptr;
}

// Template alias declaration: template<typename T> using Ptr = T*;
struct DeferredAliasMemberTemplateSegment {
	StringHandle name;
	TemplateAstNodeVector template_args;
	bool has_template_arguments = false;
};

inline TemplateVector<DeferredAliasMemberTemplateSegment, 4> makeDeferredAliasMemberTemplateSegments(
	StringHandle target_member_template_name,
	TemplateAstNodeVector target_member_template_args) {
	TemplateVector<DeferredAliasMemberTemplateSegment, 4> segments;
	if (target_member_template_name.isValid()) {
		DeferredAliasMemberTemplateSegment segment;
		segment.name = target_member_template_name;
		segment.has_template_arguments = !target_member_template_args.empty();
		segment.template_args = std::move(target_member_template_args);
		segments.push_back(std::move(segment));
	}
	return segments;
}

class TemplateAliasNode;

void journalTemplateAliasDeclarationRewrite(TemplateAliasNode& node);

class TemplateAliasNode {
public:
	TemplateAliasNode() = delete;
	TemplateAliasNode(TemplateParameterVector template_params,
					  TemplateParamNameVector param_names,
					  StringHandle alias_name,
					  const TypeSpecifierNode& target_type)
		: template_parameters_(std::move(template_params)), template_param_names_(std::move(param_names)), alias_name_(alias_name), target_type_(target_type), is_deferred_(false) {}
	TemplateAliasNode(TemplateParameterVector template_params,
					  TemplateParamNameVector param_names,
					  StringHandle alias_name,
					  ASTNode target_type)
		: TemplateAliasNode(std::move(template_params), std::move(param_names), alias_name, target_type.as<TypeSpecifierNode>()) {}

	// Constructor for deferred template instantiation (Option 1)
	TemplateAliasNode(TemplateParameterVector template_params,
					  TemplateParamNameVector param_names,
					  StringHandle alias_name,
					  const TypeSpecifierNode& target_type,
					  StringHandle target_template_name,
					  TemplateAstNodeVector target_template_args)
		: template_parameters_(std::move(template_params)), template_param_names_(std::move(param_names)), alias_name_(alias_name), target_type_(target_type), is_deferred_(true), target_template_name_(target_template_name), target_template_args_(std::move(target_template_args)) {}
	TemplateAliasNode(TemplateParameterVector template_params,
					  TemplateParamNameVector param_names,
					  StringHandle alias_name,
					  const TypeSpecifierNode& target_type,
					  StringHandle target_template_name,
					  TemplateAstNodeVector target_template_args,
					  StringHandle target_member_template_name,
					  TemplateAstNodeVector target_member_template_args)
		: TemplateAliasNode(
			std::move(template_params),
			std::move(param_names),
			alias_name,
			target_type,
			target_template_name,
			std::move(target_template_args),
			makeDeferredAliasMemberTemplateSegments(
				target_member_template_name,
				std::move(target_member_template_args))) {}
	TemplateAliasNode(TemplateParameterVector template_params,
					  TemplateParamNameVector param_names,
					  StringHandle alias_name,
					  const TypeSpecifierNode& target_type,
					  StringHandle target_template_name,
					  TemplateAstNodeVector target_template_args,
					  TemplateVector<DeferredAliasMemberTemplateSegment, 4> target_member_template_segments)
		: template_parameters_(std::move(template_params)),
		  template_param_names_(std::move(param_names)),
		  alias_name_(alias_name),
		  target_type_(target_type),
		  is_deferred_(true),
		  target_template_name_(target_template_name),
		  target_template_args_(std::move(target_template_args)),
		  target_member_template_segments_(std::move(target_member_template_segments)) {}
	TemplateAliasNode(TemplateParameterVector template_params,
					  TemplateParamNameVector param_names,
					  StringHandle alias_name,
					  ASTNode target_type,
					  StringHandle target_template_name,
					  TemplateAstNodeVector target_template_args)
		: TemplateAliasNode(std::move(template_params), std::move(param_names), alias_name, target_type.as<TypeSpecifierNode>(), target_template_name, std::move(target_template_args)) {}
	TemplateAliasNode(TemplateParameterVector template_params,
					  TemplateParamNameVector param_names,
					  StringHandle alias_name,
					  ASTNode target_type,
					  StringHandle target_template_name,
					  TemplateAstNodeVector target_template_args,
					  StringHandle target_member_template_name,
					  TemplateAstNodeVector target_member_template_args)
		: TemplateAliasNode(
			std::move(template_params),
			std::move(param_names),
			alias_name,
			target_type.as<TypeSpecifierNode>(),
			target_template_name,
			std::move(target_template_args),
			makeDeferredAliasMemberTemplateSegments(
				target_member_template_name,
				std::move(target_member_template_args))) {}
	TemplateAliasNode(TemplateParameterVector template_params,
					  TemplateParamNameVector param_names,
					  StringHandle alias_name,
					  ASTNode target_type,
					  StringHandle target_template_name,
					  TemplateAstNodeVector target_template_args,
					  TemplateVector<DeferredAliasMemberTemplateSegment, 4> target_member_template_segments)
		: TemplateAliasNode(std::move(template_params), std::move(param_names), alias_name, target_type.as<TypeSpecifierNode>(), target_template_name, std::move(target_template_args), std::move(target_member_template_segments)) {}

	const TemplateParameterVector& template_parameters() const { return template_parameters_; }
	const TemplateParamNameVector& template_param_names() const { return template_param_names_; }
	std::string_view alias_name() const { return alias_name_.view(); }
	const TypeSpecifierNode& target_type() const { return target_type_; }
	void setArrayBoundExpressions(std::vector<ASTNode> expressions) {
		journalTemplateAliasDeclarationRewrite(*this);
		array_bound_expressions_ = std::move(expressions);
	}
	std::span<const ASTNode> arrayBoundExpressions() const { return {array_bound_expressions_.data(), array_bound_expressions_.size()}; }

	// Deferred instantiation support
	bool is_deferred() const { return is_deferred_; }
	std::string_view target_template_name() const { return target_template_name_.view(); }
	std::span<const ASTNode> target_template_args() const { return std::span<const ASTNode>(target_template_args_.data(), target_template_args_.size()); }
	bool hasDeferredMemberTarget() const { return !target_member_template_segments_.empty(); }
	std::span<const DeferredAliasMemberTemplateSegment> targetMemberTemplateSegments() const { return std::span<const DeferredAliasMemberTemplateSegment>(target_member_template_segments_.data(), target_member_template_segments_.size()); }
	StringHandle targetMemberTemplateNameHandle() const { return hasDeferredMemberTarget() ? target_member_template_segments_[0].name : StringHandle{}; }
	std::string_view targetMemberTemplateName() const { return targetMemberTemplateNameHandle().view(); }
	std::span<const ASTNode> targetMemberTemplateArgs() const {
		if (!hasDeferredMemberTarget()) {
			return {};
		}
		const TemplateAstNodeVector& args = target_member_template_segments_[0].template_args;
		return std::span<const ASTNode>(args.data(), args.size());
	}

	// Get the underlying TypeSpecifierNode
	TypeSpecifierNode& target_type_node() {
		journalTemplateAliasDeclarationRewrite(*this);
		return target_type_;
	}
	const TypeSpecifierNode& target_type_node() const { return target_type_; }
	TemplateDeclId template_decl_id() const { return template_decl_id_; }
	bool has_template_decl_id() const { return static_cast<bool>(template_decl_id_); }
	void set_template_decl_id(TemplateDeclId template_decl_id) {
		journalTemplateAliasDeclarationRewrite(*this);
		template_decl_id_ = template_decl_id;
	}

private:
	TemplateParameterVector template_parameters_;
	TemplateParamNameVector template_param_names_;	 // Parameter names for lookup
	StringHandle alias_name_;  // The name of the alias (e.g., "Ptr")
	TypeSpecifierNode target_type_;  // The target type (e.g., T*)
	std::vector<ASTNode> array_bound_expressions_;

	// Deferred instantiation (Option 1: cleaner than string parsing)
	TemplateDeclId template_decl_id_;
	bool is_deferred_;  // True if target is a template with unresolved parameters
	StringHandle target_template_name_;	// Template name (e.g., "integral_constant")
	TemplateAstNodeVector target_template_args_;	// Unevaluated argument AST nodes
	TemplateVector<DeferredAliasMemberTemplateSegment, 4> target_member_template_segments_;	// Dependent member chain (e.g., "type::rebind")
};

// Deduction guide declaration: template<typename T> ClassName(T) -> ClassName<T>;
// Enables class template argument deduction (CTAD) in C++17
class DeductionGuideNode {
public:
	DeductionGuideNode() = delete;
	DeductionGuideNode(TemplateParameterVector template_params,
					   std::string_view class_name,
					   OverloadVector<TypeSpecifierNode, 4> guide_params,
					   std::vector<ASTNode> deduced_template_args)
		: template_parameters_(std::move(template_params)), class_name_(class_name), guide_parameters_(std::move(guide_params)), deduced_template_args_(std::move(deduced_template_args)) {}

	const TemplateParameterVector& template_parameters() const { return template_parameters_; }
	std::string_view class_name() const { return class_name_; }
	const OverloadVector<TypeSpecifierNode, 4>& guide_parameters() const {
		return guide_parameters_;
	}
	std::span<const ASTNode> deduced_template_args() const { return deduced_template_args_; }

private:
	TemplateParameterVector template_parameters_;
	std::string_view class_name_;  // Name of the class template
	OverloadVector<TypeSpecifierNode, 4> guide_parameters_;
	std::vector<ASTNode> deduced_template_args_;
};

// Forward declarations
class TemplateClassDeclarationNode;
class VariableDeclarationNode;

// Variable template declaration: template<typename T> constexpr T pi = T(3.14159265358979323846);
class TemplateVariableDeclarationNode;

void journalTemplateVariableDeclarationRewrite(TemplateVariableDeclarationNode& node);

class TemplateVariableDeclarationNode {
public:
	TemplateVariableDeclarationNode() = delete;
	TemplateVariableDeclarationNode(TemplateParameterVector template_params, ASTNode variable_decl)
		: template_parameters_(std::move(template_params)), variable_declaration_(variable_decl) {}

	const TemplateParameterVector& template_parameters() const { return template_parameters_; }
	VariableDeclarationNode& variable_declaration() {
		journalTemplateVariableDeclarationRewrite(*this);
		return variable_declaration_.as<VariableDeclarationNode>();
	}
	const VariableDeclarationNode& variable_declaration() const { return variable_declaration_.as<VariableDeclarationNode>(); }
	bool has_initializer_replay_position() const { return initializer_replay_position_.has_value(); }
	const std::optional<SaveHandle>& initializer_replay_position() const { return initializer_replay_position_; }
	const TemplateDefinitionLookupContext& initializer_definition_lookup_context() const { return initializer_definition_lookup_context_; }
	void set_initializer_replay_metadata(
		SaveHandle initializer_position,
		const TemplateDefinitionLookupContext& definition_lookup_context) {
		journalTemplateVariableDeclarationRewrite(*this);
		initializer_replay_position_ = initializer_position;
		initializer_definition_lookup_context_ = definition_lookup_context;
	}

	// Get the underlying VariableDeclarationNode
	VariableDeclarationNode& variable_decl_node() {
		journalTemplateVariableDeclarationRewrite(*this);
		return variable_declaration_.as<VariableDeclarationNode>();
	}
	const VariableDeclarationNode& variable_decl_node() const { return variable_declaration_.as<VariableDeclarationNode>(); }
	TemplateDeclId template_decl_id() const { return template_decl_id_; }
	bool has_template_decl_id() const { return static_cast<bool>(template_decl_id_); }
	void set_template_decl_id(TemplateDeclId template_decl_id) {
		journalTemplateVariableDeclarationRewrite(*this);
		template_decl_id_ = template_decl_id;
	}

private:
	TemplateParameterVector template_parameters_;
	ASTNode variable_declaration_;  // VariableDeclarationNode
	std::optional<SaveHandle> initializer_replay_position_;
	TemplateDefinitionLookupContext initializer_definition_lookup_context_;
	TemplateDeclId template_decl_id_;
};

// Storage class specifiers
enum class StorageClass {
	None,	  // No storage class specified (automatic for local, external for global)
	Static,	// static keyword
	Extern,	// extern keyword
	Register,  // register keyword (deprecated in C++17)
	Mutable	// mutable keyword (for class members)
};

#include "TemplateEnvironment.h"

class VariableDeclarationNode;

void journalVariableDeclarationRewrite(VariableDeclarationNode& node);

class VariableDeclarationNode {
public:
	explicit VariableDeclarationNode(ASTNode declaration_node, std::optional<ASTNode> initializer = std::nullopt, StorageClass storage_class = StorageClass::None)
		: declaration_node_(declaration_node), initializer_(initializer), storage_class_(storage_class), is_constexpr_(false), is_constinit_(false) {}

	DeclarationNode& declaration() {
		journalVariableDeclarationRewrite(*this);
		return declaration_node_.as<DeclarationNode>();
	}
	const DeclarationNode& declaration() const { return declaration_node_.as<DeclarationNode>(); }
	ASTNode& declaration_node() {
		journalVariableDeclarationRewrite(*this);
		return declaration_node_;
	}
	const ASTNode& declaration_node() const { return declaration_node_; }
	const std::optional<ASTNode>& initializer() const { return initializer_; }
	StorageClass storage_class() const { return storage_class_; }
	bool is_thread_local() const { return is_thread_local_; }
	void set_initializer(std::optional<ASTNode> initializer) {
		journalVariableDeclarationRewrite(*this);
		initializer_ = std::move(initializer);
	}
	void set_is_thread_local(bool is_thread_local) {
		journalVariableDeclarationRewrite(*this);
		is_thread_local_ = is_thread_local;
	}

	void set_is_constexpr(bool is_constexpr) {
		journalVariableDeclarationRewrite(*this);
		is_constexpr_ = is_constexpr;
	}
	bool is_constexpr() const { return is_constexpr_; }

	void set_is_constinit(bool is_constinit) {
		journalVariableDeclarationRewrite(*this);
		is_constinit_ = is_constinit;
	}
	bool is_constinit() const { return is_constinit_; }

	void set_linkage(Linkage linkage) {
		journalVariableDeclarationRewrite(*this);
		linkage_ = linkage;
	}
	Linkage linkage() const { return linkage_; }

	void set_is_linkage_specification_declaration(bool is_linkage_specification_declaration) {
		journalVariableDeclarationRewrite(*this);
		is_linkage_specification_declaration_ = is_linkage_specification_declaration;
	}
	bool is_linkage_specification_declaration() const { return is_linkage_specification_declaration_; }

	void set_is_selectany(bool is_selectany) {
		journalVariableDeclarationRewrite(*this);
		is_selectany_ = is_selectany;
	}
	bool is_selectany() const { return is_selectany_; }

	AccessSpecifier access() const { return access_; }
	void set_access(AccessSpecifier access) {
		if (access_ == access) {
			return;
		}
		journalVariableDeclarationRewrite(*this);
		access_ = access;
	}

	TemplateDeclId variable_template_primary() const { return variable_template_primary_; }
	TypeId variable_template_specialization() const { return variable_template_specialization_; }
	TypeId variable_template_declared_type() const { return variable_template_declared_type_; }
	bool has_variable_template_identity() const { return variable_template_primary_ && variable_template_specialization_; }
	void set_variable_template_identity(TemplateDeclId primary, TypeId specialization, TypeId declared_type) {
		journalVariableDeclarationRewrite(*this);
		variable_template_primary_ = primary;
		variable_template_specialization_ = specialization;
		variable_template_declared_type_ = declared_type;
	}

	template <typename NameContainer, typename ArgContainer>
	void set_outer_template_bindings(const NameContainer& template_param_names, const ArgContainer& template_args) {
		journalVariableDeclarationRewrite(*this);
		journalOuterTemplateBindingRewrite(this, outer_template_param_names_, outer_template_args_, outer_template_environment_snapshot_node_);
		outer_template_param_names_.clear();
		outer_template_args_.clear();
		outer_template_param_names_.reserve(template_param_names.size());
		outer_template_args_.reserve(template_args.size());

		for (StringHandle param_name : template_param_names) {
			outer_template_param_names_.push_back(param_name);
		}

		for (const auto& arg : template_args) {
			using ArgT = std::remove_cvref_t<decltype(arg)>;
			if constexpr (std::is_same_v<ArgT, TypeInfo::TemplateArgInfo>) {
				outer_template_args_.push_back(arg);
			} else {
				outer_template_args_.push_back(toTemplateArgInfo(arg));
			}
		}
		outer_template_environment_snapshot_node_ = nullptr;
	}

	void set_outer_template_bindings(const TemplateEnvironmentSnapshotNode* snapshot_node) {
		journalVariableDeclarationRewrite(*this);
		journalOuterTemplateBindingRewrite(this, outer_template_param_names_, outer_template_args_, outer_template_environment_snapshot_node_);
		outer_template_environment_snapshot_node_ = snapshot_node;
	}

	bool has_outer_template_bindings() const { return outer_template_environment_snapshot_node_ != nullptr; }
	const TemplateEnvironmentSnapshotNode* outer_template_environment_snapshot() const { return outer_template_environment_snapshot_node_; }
	const TemplateParamNameVector& outer_template_param_names() const { return outer_template_param_names_; }
	const TemplateArgInfoVector& outer_template_args() const { return outer_template_args_; }

private:
	ASTNode declaration_node_;
	std::optional<ASTNode> initializer_;
	StorageClass storage_class_;
	Linkage linkage_ = Linkage::None;
	bool is_linkage_specification_declaration_ = false;
	bool is_thread_local_ = false;
	bool is_constexpr_;
	bool is_constinit_;
	bool is_selectany_ = false;
	AccessSpecifier access_ = AccessSpecifier::Public;
	TemplateDeclId variable_template_primary_;
	TypeId variable_template_specialization_;
	TypeId variable_template_declared_type_;
	const TemplateEnvironmentSnapshotNode* outer_template_environment_snapshot_node_{};
	TemplateParamNameVector outer_template_param_names_;
	TemplateArgInfoVector outer_template_args_;
};

inline bool is_variable_or_template_variable(const ASTNode& node) {
	return node.is<VariableDeclarationNode>() || node.is<TemplateVariableDeclarationNode>();
}

/// Get the VariableDeclarationNode from an ASTNode that is either a
/// VariableDeclarationNode or TemplateVariableDeclarationNode.
/// Returns nullptr if the node is neither type.
inline const VariableDeclarationNode* get_variable_decl_node(const ASTNode& node) {
	if (const VariableDeclarationNode* direct = node.get_if<VariableDeclarationNode>()) {
		return direct;
	}
	if (const TemplateVariableDeclarationNode* tmpl = node.get_if<TemplateVariableDeclarationNode>()) {
		return &tmpl->variable_decl_node();
	}
	return nullptr;
}

inline const VariableDeclarationNode* get_variable_decl_node(const std::optional<ASTNode>& node) {
	if (!node.has_value()) {
		return nullptr;
	}
	return get_variable_decl_node(*node);
}

/// Non-const version of get_variable_decl_node
inline VariableDeclarationNode* get_variable_decl_node_mut(ASTNode& node) {
	if (VariableDeclarationNode* direct = node.get_if<VariableDeclarationNode>()) {
		return direct;
	}
	if (TemplateVariableDeclarationNode* tmpl = node.get_if<TemplateVariableDeclarationNode>()) {
		return &tmpl->variable_decl_node();
	}
	return nullptr;
}

// Structured binding declaration node (C++17 feature)
// Represents: auto [a, b, c] = expr;
class StructuredBindingNode {
public:
	StructuredBindingNode() = delete;
	StructuredBindingNode(std::vector<StringHandle> identifiers,
						  ASTNode initializer,
						  CVQualifier cv_qualifiers,
						  ReferenceQualifier ref_qualifier,
						  Token bracket_token)
		: identifiers_(std::move(identifiers)), initializer_(initializer), cv_qualifiers_(cv_qualifiers),
		  ref_qualifier_(ref_qualifier), bracket_token_(bracket_token) {}

	std::span<const StringHandle> identifiers() const { return identifiers_; }
	const ASTNode& initializer() const { return initializer_; }
	CVQualifier cv_qualifiers() const { return cv_qualifiers_; }
	ReferenceQualifier ref_qualifier() const { return ref_qualifier_; }
	const Token& bracket_token() const { return bracket_token_; }

	bool is_const() const {
		return (static_cast<uint8_t>(cv_qualifiers_) & static_cast<uint8_t>(CVQualifier::Const)) != 0;
	}

	bool is_lvalue_reference() const {
		return ref_qualifier_ == ReferenceQualifier::LValueReference;
	}

	bool is_rvalue_reference() const {
		return ref_qualifier_ == ReferenceQualifier::RValueReference;
	}

private:
	std::vector<StringHandle> identifiers_;	// Binding names: [a, b, c]
	ASTNode initializer_;					  // Expression to decompose
	CVQualifier cv_qualifiers_;				// const/volatile qualifiers
	ReferenceQualifier ref_qualifier_;		   // &, &&, or none
	Token bracket_token_;					   // '[' that opens the identifier list
};

// Member initializer for constructor initializer lists
struct MemberInitializer {
	std::string_view member_name;
	ASTNode initializer_expr;

	MemberInitializer(std::string_view name, ASTNode expr)
		: member_name(name), initializer_expr(expr) {}
};

// Base class initializer for constructor initializer lists
struct BaseInitializer {
	StringHandle base_class_name;
	std::vector<ASTNode> arguments;

	BaseInitializer(StringHandle name, std::vector<ASTNode> args)
		: base_class_name(name), arguments(std::move(args)) {}

	StringHandle getBaseClassName() const {
		return base_class_name;
	}
};

// Delegating constructor initializer (C++11 feature)
struct DelegatingInitializer {
	std::vector<ASTNode> arguments;

	explicit DelegatingInitializer(std::vector<ASTNode> args)
		: arguments(std::move(args)) {}
};

// Constructor declaration node
void journalConstructorDeclarationRewrite(ConstructorDeclarationNode& node);

class ConstructorDeclarationNode {
public:
	ConstructorDeclarationNode() = delete;
	ConstructorDeclarationNode(StringHandle struct_name_handle, StringHandle name_handle)
		: struct_name_(struct_name_handle), name_(name_handle), is_implicit_(false) {}

	StringHandle struct_name() const { return struct_name_; }
	StringHandle name() const { return name_; }
	TypeIndex owning_type_index() const { return owning_type_index_; }
	AccessSpecifier access() const { return static_cast<AccessSpecifier>(access_); }
	void set_access(AccessSpecifier access) {
		if (this->access() == access) {
			return;
		}
		journalConstructorDeclarationRewrite(*this);
		access_ = static_cast<uint8_t>(access);
	}
	Token name_token() const { return Token(Token::Type::Identifier, StringTable::getStringView(name_), 0, 0, 0); }	// Create token on demand
	std::span<const ASTNode> parameter_nodes() const { return parameter_nodes_; }
	std::span<ASTNode> parameter_nodes() { return parameter_nodes_; }
	std::span<const MemberInitializer> member_initializers() const { return member_initializers_; }
	std::span<const BaseInitializer> base_initializers() const { return base_initializers_; }
	const std::optional<DelegatingInitializer>& delegating_initializer() const { return delegating_initializer_; }
	bool is_implicit() const { return is_implicit_; }
	bool is_explicitly_defaulted() const { return is_explicitly_defaulted_; }
	bool was_defaulted_on_first_declaration() const { return was_defaulted_on_first_declaration_; }

	void add_parameter_node(ASTNode parameter_node) {
		journalConstructorDeclarationRewrite(*this);
		parameter_nodes_.push_back(parameter_node);
	}

	// Update parameter nodes from the definition (to use definition's parameter names)
	// C++ allows declaration and definition to have different parameter names
	void update_parameter_nodes_from_definition(std::span<const ASTNode> definition_params) {
		if (definition_params.size() != parameter_nodes_.size()) {
			return; // Signature mismatch - shouldn't happen after validation
		}
		journalConstructorDeclarationRewrite(*this);
		parameter_nodes_.assign(definition_params.begin(), definition_params.end());
	}

	void add_member_initializer(std::string_view member_name, ASTNode initializer_expr) {
		journalConstructorDeclarationRewrite(*this);
		member_initializers_.emplace_back(member_name, initializer_expr);
		updateInitializerOwnershipPhase();
	}

	void add_base_initializer(StringHandle base_name, std::vector<ASTNode> args) {
		journalConstructorDeclarationRewrite(*this);
		base_initializers_.emplace_back(base_name, std::move(args));
		updateInitializerOwnershipPhase();
	}

	void set_delegating_initializer(std::vector<ASTNode> args) {
		journalConstructorDeclarationRewrite(*this);
		delegating_initializer_.emplace(std::move(args));
		updateInitializerOwnershipPhase();
	}

	void replace_initializers(
		std::vector<MemberInitializer> member_initializers,
		std::vector<BaseInitializer> base_initializers,
		std::optional<DelegatingInitializer> delegating_initializer) {
		journalConstructorDeclarationRewrite(*this);
		member_initializers_ = std::move(member_initializers);
		base_initializers_ = std::move(base_initializers);
		delegating_initializer_ = std::move(delegating_initializer);
		updateInitializerOwnershipPhase();
	}

	void set_is_implicit(bool implicit) {
		journalConstructorDeclarationRewrite(*this);
		is_implicit_ = implicit;
	}
	void set_is_variadic(bool variadic) {
		journalConstructorDeclarationRewrite(*this);
		is_variadic_ = variadic;
	}
	bool is_variadic() const {
		return is_variadic_;
	}
	void set_is_deleted(bool deleted) {
		journalConstructorDeclarationRewrite(*this);
		is_deleted_ = deleted;
	}
	bool is_deleted() const { return is_deleted_; }
	void set_is_explicitly_defaulted(bool explicitly_defaulted) {
		journalConstructorDeclarationRewrite(*this);
		is_explicitly_defaulted_ = explicitly_defaulted;
	}
	void set_was_defaulted_on_first_declaration(bool was_defaulted) {
		journalConstructorDeclarationRewrite(*this);
		was_defaulted_on_first_declaration_ = was_defaulted;
	}
	void set_owning_type_index(TypeIndex owning_type_index) {
		journalConstructorDeclarationRewrite(*this);
		owning_type_index_ = owning_type_index;
	}

	const std::optional<ASTNode>& get_definition() const {
		return definition_block_;
	}

	bool set_definition(ASTNode block_node) {
		if (definition_block_.has_value())
			return false;
		journalConstructorDeclarationRewrite(*this);
		assert(body_state_tag_ != BodyStateTag::FailedSubstitution);
		assert(ownership_phase_ != AstOwnershipPhase::SemaNormalized);
		definition_block_.emplace(block_node);
		body_state_tag_ = BodyStateTag::Materialized;
		updateInitializerOwnershipPhase();
		return true;
	}

	// Body-state query API — mirrors FunctionDeclarationNode (item #2).
	enum class BodyStateTag : uint8_t {
		NotMaterialized = 0,
		Materialized = 1,
		FailedSubstitution = 2,
	};

	BodyStateTag body_state_tag() const { return body_state_tag_; }

	// Category A / C: body is parsed and ready.
	bool is_materialized() const { return body_state_tag_ == BodyStateTag::Materialized; }

	// Substitution failure was recorded; the decl must not be re-probed.
	bool failed_substitution() const { return body_state_tag_ == BodyStateTag::FailedSubstitution; }

	// Category B: is there still a body to materialise?
	bool needs_body_materialization() const {
		return !is_materialized() && !failed_substitution();
	}

	// Category E: is there any source we can recover a body from?
	bool has_any_body_source() const {
		return is_materialized() || (has_template_body_ && !failed_substitution());
	}

	// Diagnostic payload for a cached substitution failure.
	StringHandle substitution_failure_reason() const { return substitution_failure_reason_; }

	// Record a substitution failure on a freshly-cloned instantiation node.
	void mark_failed_substitution(StringHandle reason) {
		journalConstructorDeclarationRewrite(*this);
		assert(body_state_tag_ == BodyStateTag::NotMaterialized);
		assert(!definition_block_.has_value());
		body_state_tag_ = BodyStateTag::FailedSubstitution;
		substitution_failure_reason_ = reason;
	}

	// Pre-computed mangled name for consistent access across all compiler stages
	void set_mangled_name(std::string_view name) {
		journalConstructorDeclarationRewrite(*this);
		mangled_name_ = name;
	}
	std::string_view mangled_name() const { return mangled_name_; }
	bool has_mangled_name() const { return !mangled_name_.empty(); }

	// noexcept specifier support
	void set_noexcept(bool is_noexcept) {
		journalConstructorDeclarationRewrite(*this);
		is_noexcept_ = is_noexcept;
	}
	bool is_noexcept() const { return is_noexcept_; }
	// A dependent noexcept(expr) operand is retained until a class-template
	// specialization substitutes it, then re-evaluated to set is_noexcept.
	void set_noexcept_expression(ExpressionHandle expr) {
		journalConstructorDeclarationRewrite(*this);
		noexcept_expression_ = expr;
	}
	const std::optional<ExpressionHandle>& noexcept_expression() const { return noexcept_expression_; }
	bool has_noexcept_expression() const { return noexcept_expression_.has_value(); }
	void clear_noexcept_expression() {
		journalConstructorDeclarationRewrite(*this);
		noexcept_expression_.reset();
	}

	// explicit specifier support (for future use)
	void set_explicit(bool is_explicit) {
		journalConstructorDeclarationRewrite(*this);
		is_explicit_ = is_explicit;
	}
	bool is_explicit() const { return is_explicit_; }
	void set_explicit_condition(ExprId condition) {
		journalConstructorDeclarationRewrite(*this);
		explicit_condition_ = condition;
	}
	ExprId explicit_condition() const { return explicit_condition_; }

	// constexpr specifier support (for future use)
	void set_constexpr(bool is_constexpr) {
		journalConstructorDeclarationRewrite(*this);
		is_constexpr_ = is_constexpr;
	}
	bool is_constexpr() const { return is_constexpr_; }

	// C++ inline constructor: `inline`, an in-class definition (including
	// first-declaration `= default`), or an inherited constructor.
	void set_is_inline(bool is_inline) {
		journalConstructorDeclarationRewrite(*this);
		is_inline_ = is_inline;
	}
	bool is_inline() const { return is_inline_; }

	// requires clause support (C++20)
	void set_requires_clause(ASTNode requires_clause) {
		journalConstructorDeclarationRewrite(*this);
		requires_clause_ = requires_clause;
	}
	const std::optional<ASTNode>& requires_clause() const { return requires_clause_; }
	bool has_requires_clause() const { return requires_clause_.has_value(); }

	void set_template_parameters(const TemplateParameterVector& template_parameters) {
		journalConstructorDeclarationRewrite(*this);
		template_parameters_ = template_parameters;
		if (ownership_phase_ != AstOwnershipPhase::SemaNormalized) {
			ownership_phase_ = AstOwnershipPhase::ParserPattern;
		}
	}
	void add_template_parameter(const TemplateParameterNode& template_parameter) {
		journalConstructorDeclarationRewrite(*this);
		template_parameters_.push_back(template_parameter);
		if (ownership_phase_ != AstOwnershipPhase::SemaNormalized) {
			ownership_phase_ = AstOwnershipPhase::ParserPattern;
		}
	}
	const TemplateParameterVector& template_parameters() const { return template_parameters_; }
	bool has_template_parameters() const { return !template_parameters_.empty(); }

	// Template body position: for member function template constructors whose bodies
	// are deferred to instantiation time (two-phase lookup, C++ §13.9.2).
	void set_template_body_position(SaveHandle handle) {
		journalConstructorDeclarationRewrite(*this);
		has_template_body_ = true;
		template_body_position_handle_ = handle;
		if (!is_materialized() && ownership_phase_ != AstOwnershipPhase::SemaNormalized) {
			ownership_phase_ = AstOwnershipPhase::ParserDeferredBody;
		}
	}
	bool has_template_body_position() const { return has_template_body_; }
	SaveHandle template_body_position() const { return template_body_position_handle_; }

	AstOwnershipPhase ownership_phase() const { return ownership_phase_; }
	void markSemaNormalized() const {
		assert(ownership_phase_ == AstOwnershipPhase::ConcreteMaterialized ||
			ownership_phase_ == AstOwnershipPhase::SemaNormalized);
		if (ownership_phase_ != AstOwnershipPhase::SemaNormalized) {
			journalConstructorDeclarationRewrite(const_cast<ConstructorDeclarationNode&>(*this));
			ownership_phase_ = AstOwnershipPhase::SemaNormalized;
		}
	}

	bool hasParserDeferredInitializerPack() const {
		for (const auto& member_init : member_initializers_) {
			if (isTopLevelPackExpansionExpr(member_init.initializer_expr)) {
				return true;
			}
		}
		for (const auto& base_init : base_initializers_) {
			for (const auto& arg : base_init.arguments) {
				if (isTopLevelPackExpansionExpr(arg)) {
					return true;
				}
			}
		}
		if (delegating_initializer_.has_value()) {
			for (const auto& arg : delegating_initializer_->arguments) {
				if (isTopLevelPackExpansionExpr(arg)) {
					return true;
				}
			}
		}
		return false;
	}
	void set_template_initializer_list_position(SaveHandle handle) {
		journalConstructorDeclarationRewrite(*this);
		has_template_initializer_list_ = true;
		template_initializer_list_position_handle_ = handle;
		if (!is_materialized() && ownership_phase_ != AstOwnershipPhase::SemaNormalized) {
			ownership_phase_ = AstOwnershipPhase::ParserDeferredBody;
		}
	}
	bool has_template_initializer_list_position() const { return has_template_initializer_list_; }
	SaveHandle template_initializer_list_position() const { return template_initializer_list_position_handle_; }

	template <typename NameContainer, typename ArgContainer>
	void set_outer_template_bindings(const NameContainer& template_param_names, const ArgContainer& template_args) {
		journalOuterTemplateBindingRewrite(this, outer_template_param_names_, outer_template_args_, outer_template_environment_snapshot_node_);
		outer_template_param_names_.clear();
		outer_template_args_.clear();
		outer_template_param_names_.reserve(template_param_names.size());
		outer_template_args_.reserve(template_args.size());

		for (StringHandle param_name : template_param_names) {
			outer_template_param_names_.push_back(param_name);
		}

		for (const auto& arg : template_args) {
			using ArgT = std::remove_cvref_t<decltype(arg)>;
			if constexpr (std::is_same_v<ArgT, TypeInfo::TemplateArgInfo>) {
				outer_template_args_.push_back(arg);
			} else {
				outer_template_args_.push_back(toTemplateArgInfo(arg));
			}
		}
		outer_template_environment_snapshot_node_ = nullptr;
	}

	void set_outer_template_bindings(const TemplateEnvironmentSnapshotNode* snapshot_node) {
		journalOuterTemplateBindingRewrite(this, outer_template_param_names_, outer_template_args_, outer_template_environment_snapshot_node_);
		outer_template_environment_snapshot_node_ = snapshot_node;
	}

	bool has_outer_template_bindings() const { return outer_template_environment_snapshot_node_ != nullptr; }
	const TemplateEnvironmentSnapshotNode* outer_template_environment_snapshot() const { return outer_template_environment_snapshot_node_; }
	const TemplateParamNameVector& outer_template_param_names() const { return outer_template_param_names_; }
	const TemplateArgInfoVector& outer_template_args() const { return outer_template_args_; }
	void set_lazy_member_registry_key(StringHandle key) {
		journalConstructorDeclarationRewrite(*this);
		lazy_member_registry_key_ = key;
	}
	StringHandle lazy_member_registry_key() const { return lazy_member_registry_key_; }
	bool has_lazy_member_registry_key() const { return lazy_member_registry_key_.isValid(); }
	void set_template_specialization_source(const ConstructorDeclarationNode* source) {
		journalConstructorDeclarationRewrite(*this);
		template_specialization_source_ = source;
	}
	const ConstructorDeclarationNode* template_specialization_source() const {
		return template_specialization_source_;
	}

private:
	void updateInitializerOwnershipPhase() {
		if (ownership_phase_ == AstOwnershipPhase::SemaNormalized ||
			ownership_phase_ == AstOwnershipPhase::ParserPattern) {
			return;
		}
		if (hasParserDeferredInitializerPack()) {
			ownership_phase_ = AstOwnershipPhase::ParserDeferredBody;
		} else if (is_materialized() && ownership_phase_ == AstOwnershipPhase::ParserDeferredBody) {
			ownership_phase_ = AstOwnershipPhase::ConcreteMaterialized;
		}
	}

	StringHandle struct_name_;
	StringHandle name_;
	std::vector<ASTNode> parameter_nodes_;
	std::vector<MemberInitializer> member_initializers_;
	std::vector<BaseInitializer> base_initializers_;	 // Base class initializers
	std::optional<DelegatingInitializer> delegating_initializer_;  // Delegating constructor call
	std::optional<ASTNode> definition_block_;  // Store ASTNode to keep BlockNode alive
	bool is_implicit_;  // True if this is an implicitly generated default constructor
	bool is_explicitly_defaulted_ = false;  // True for user-declared constructors spelled '= default'
	bool was_defaulted_on_first_declaration_ : 1 = false;
	bool is_variadic_ : 1 = false;
	bool is_deleted_ : 1 = false;
	uint8_t access_ : 2 = static_cast<uint8_t>(AccessSpecifier::Public);
	bool is_noexcept_ = false;  // noexcept specifier
	bool is_explicit_ = false;  // explicit specifier
	ExprId explicit_condition_{}; // Dependent operand, owned by FrontendContext::dependentExpressions
	bool is_constexpr_ = false;	// constexpr specifier
	bool is_inline_ = false;  // True if the constructor has C++ inline semantics
	std::string_view mangled_name_;	// Pre-computed mangled name (points to ChunkedStringAllocator storage)
	std::optional<ExpressionHandle> noexcept_expression_;	// Retained dependent noexcept(expr)
	std::optional<ASTNode> requires_clause_;	 // C++20 trailing requires clause
	TemplateParameterVector template_parameters_;
	bool has_template_body_ = false;
	bool has_template_initializer_list_ = false;
	SaveHandle template_body_position_handle_;  // Handle to saved position for template body
	SaveHandle template_initializer_list_position_handle_{};  // Handle to saved position for constructor initializer list
	const TemplateEnvironmentSnapshotNode* outer_template_environment_snapshot_node_{};
	TemplateParamNameVector outer_template_param_names_;
	TemplateArgInfoVector outer_template_args_;
	TypeIndex owning_type_index_{};
	BodyStateTag body_state_tag_ = BodyStateTag::NotMaterialized;
	mutable AstOwnershipPhase ownership_phase_ = AstOwnershipPhase::ConcreteMaterialized;
	StringHandle substitution_failure_reason_;  // Populated iff body_state_tag_ == FailedSubstitution
	StringHandle lazy_member_registry_key_;
	const ConstructorDeclarationNode* template_specialization_source_ = nullptr;
};

// Destructor declaration node
class DestructorDeclarationNode;
void journalDestructorDeclarationRewrite(DestructorDeclarationNode& node);

class DestructorDeclarationNode {
public:
	DestructorDeclarationNode() = delete;
	DestructorDeclarationNode(StringHandle struct_name_handle, StringHandle name_handle)
		: struct_name_(struct_name_handle), name_(name_handle) {}

	StringHandle struct_name() const { return struct_name_; }
	StringHandle name() const { return name_; }
	Token name_token() const { return Token(Token::Type::Identifier, StringTable::getStringView(name_), 0, 0, 0); }	// Create token on demand

	const std::optional<ASTNode>& get_definition() const {
		return definition_block_;
	}

	bool set_definition(ASTNode block_node) {
		if (definition_block_.has_value())
			return false;
		journalDestructorDeclarationRewrite(*this);
		assert(body_state_tag_ != BodyStateTag::FailedSubstitution);
		assert(ownership_phase_ != AstOwnershipPhase::SemaNormalized);
		definition_block_.emplace(block_node);
		body_state_tag_ = BodyStateTag::Materialized;
		ownership_phase_ = AstOwnershipPhase::ConcreteMaterialized;
		return true;
	}

	// Body-state query API — mirrors FunctionDeclarationNode (item #2).
	enum class BodyStateTag : uint8_t {
		NotMaterialized = 0,
		Materialized = 1,
		FailedSubstitution = 2,
	};

	BodyStateTag body_state_tag() const { return body_state_tag_; }

	// Category A / C: body is parsed and ready.
	bool is_materialized() const { return body_state_tag_ == BodyStateTag::Materialized; }

	// Substitution failure was recorded; the decl must not be re-probed.
	bool failed_substitution() const { return body_state_tag_ == BodyStateTag::FailedSubstitution; }

	// Category B: is there still a body to materialise?
	bool needs_body_materialization() const {
		return !is_materialized() && !failed_substitution();
	}

	// Category E: is there any source we can recover a body from?
	// A saved template body position (set when the destructor body is deferred
	// during template class parsing) or a fully-parsed block both count.
	bool has_any_body_source() const {
		return is_materialized() || (has_template_body_ && !failed_substitution());
	}

	// Saved template body position — mirrors FunctionDeclarationNode.
	// Set when the destructor's body is deferred during template class parsing
	// so that it can be replayed and materialized during template instantiation.
	void set_template_body_position(SaveHandle handle) {
		journalDestructorDeclarationRewrite(*this);
		template_body_position_ = handle;
		has_template_body_ = true;
		if (!is_materialized() && ownership_phase_ != AstOwnershipPhase::SemaNormalized) {
			ownership_phase_ = AstOwnershipPhase::ParserDeferredBody;
		}
	}
	bool has_template_body_position() const { return has_template_body_; }
	SaveHandle template_body_position() const { return template_body_position_; }

	AstOwnershipPhase ownership_phase() const { return ownership_phase_; }
	void markSemaNormalized() const {
		assert(ownership_phase_ == AstOwnershipPhase::ConcreteMaterialized ||
			ownership_phase_ == AstOwnershipPhase::SemaNormalized);
		if (ownership_phase_ != AstOwnershipPhase::SemaNormalized) {
			journalDestructorDeclarationRewrite(const_cast<DestructorDeclarationNode&>(*this));
			ownership_phase_ = AstOwnershipPhase::SemaNormalized;
		}
	}

	// Diagnostic payload for a cached substitution failure.
	StringHandle substitution_failure_reason() const { return substitution_failure_reason_; }

	// Record a substitution failure on a freshly-cloned instantiation node.
	void mark_failed_substitution(StringHandle reason) {
		journalDestructorDeclarationRewrite(*this);
		assert(body_state_tag_ == BodyStateTag::NotMaterialized);
		assert(!definition_block_.has_value());
		body_state_tag_ = BodyStateTag::FailedSubstitution;
		substitution_failure_reason_ = reason;
	}

	// Pre-computed mangled name for consistent access across all compiler stages
	void set_mangled_name(StringHandle name) {
		journalDestructorDeclarationRewrite(*this);
		mangled_name_ = name;
	}
	StringHandle mangled_name() const { return mangled_name_; }
	bool has_mangled_name() const { return mangled_name_.isValid(); }

	// noexcept specifier support
	// C++11 [class.dtor]/3: A destructor that is defaulted and not defined as
	// deleted is implicitly noexcept(true) unless a base or member destructor
	// is noexcept(false).  We default to true and clear only on explicit
	// noexcept(false).
	// has_noexcept_specifier_ distinguishes "bare noexcept / noexcept(expr)"
	// (written explicitly) from "no specifier at all".  Without an explicit
	// specifier the effective noexcept status must be inferred from base/member
	// destructors (C++20 [except.spec]/7), so callers should use
	// isStructNothrowDestructible() instead of reading is_noexcept() directly.
	void set_noexcept(bool is_noexcept) {
		journalDestructorDeclarationRewrite(*this);
		is_noexcept_ = is_noexcept;
	}
	bool is_noexcept() const { return is_noexcept_; }
	void set_noexcept_expression(ExpressionHandle expr) {
		journalDestructorDeclarationRewrite(*this);
		noexcept_expression_ = expr;
	}
	const std::optional<ExpressionHandle>& noexcept_expression() const { return noexcept_expression_; }
	bool has_noexcept_expression() const { return noexcept_expression_.has_value(); }
	void clear_noexcept_expression() {
		journalDestructorDeclarationRewrite(*this);
		noexcept_expression_.reset();
	}
	void set_has_noexcept_specifier(bool v) {
		journalDestructorDeclarationRewrite(*this);
		has_noexcept_specifier_ = v;
	}
	bool has_noexcept_specifier() const { return has_noexcept_specifier_; }

	void set_is_constexpr(bool v) {
		journalDestructorDeclarationRewrite(*this);
		is_constexpr_ = v;
	}
	bool is_constexpr() const { return is_constexpr_; }

	// C++ inline destructor: `inline` or an in-class definition (including
	// first-declaration `= default`).
	void set_is_inline(bool is_inline) {
		journalDestructorDeclarationRewrite(*this);
		is_inline_ = is_inline;
	}
	bool is_inline() const { return is_inline_; }
	// Only first-declaration `= default` can produce a trivial destructor.
	void set_was_defaulted_on_first_declaration(bool was_defaulted) {
		journalDestructorDeclarationRewrite(*this);
		was_defaulted_on_first_declaration_ = was_defaulted;
	}
	bool was_defaulted_on_first_declaration() const { return was_defaulted_on_first_declaration_; }

	template <typename NameContainer, typename ArgContainer>
	void set_outer_template_bindings(const NameContainer& template_param_names, const ArgContainer& template_args) {
		journalOuterTemplateBindingRewrite(this, outer_template_param_names_, outer_template_args_, outer_template_environment_snapshot_node_);
		outer_template_param_names_.clear();
		outer_template_args_.clear();
		outer_template_param_names_.reserve(template_param_names.size());
		outer_template_args_.reserve(template_args.size());

		for (StringHandle param_name : template_param_names) {
			outer_template_param_names_.push_back(param_name);
		}

		for (const auto& arg : template_args) {
			using ArgT = std::remove_cvref_t<decltype(arg)>;
			if constexpr (std::is_same_v<ArgT, TypeInfo::TemplateArgInfo>) {
				outer_template_args_.push_back(arg);
			} else {
				outer_template_args_.push_back(toTemplateArgInfo(arg));
			}
		}
		outer_template_environment_snapshot_node_ = nullptr;
	}

	void set_outer_template_bindings(const TemplateEnvironmentSnapshotNode* snapshot_node) {
		journalOuterTemplateBindingRewrite(this, outer_template_param_names_, outer_template_args_, outer_template_environment_snapshot_node_);
		outer_template_environment_snapshot_node_ = snapshot_node;
	}

	bool has_outer_template_bindings() const { return outer_template_environment_snapshot_node_ != nullptr; }
	const TemplateEnvironmentSnapshotNode* outer_template_environment_snapshot() const { return outer_template_environment_snapshot_node_; }
	const TemplateParamNameVector& outer_template_param_names() const { return outer_template_param_names_; }
	const TemplateArgInfoVector& outer_template_args() const { return outer_template_args_; }
	void set_lazy_member_registry_key(StringHandle key) {
		journalDestructorDeclarationRewrite(*this);
		lazy_member_registry_key_ = key;
	}
	StringHandle lazy_member_registry_key() const { return lazy_member_registry_key_; }
	bool has_lazy_member_registry_key() const { return lazy_member_registry_key_.isValid(); }

private:
	StringHandle struct_name_;  // Points directly into source text from lexer token
	StringHandle name_;			// Points directly into source text from lexer token
	std::optional<ASTNode> definition_block_;  // Store ASTNode to keep BlockNode alive
	StringHandle mangled_name_;	// Pre-computed mangled name (points to ChunkedStringAllocator storage)
	bool is_noexcept_ : 1 = true;  // C++11+: destructors are implicitly noexcept(true)
	bool has_noexcept_specifier_ : 1 = false;  // True iff an explicit noexcept / noexcept(expr) was written
	bool is_constexpr_ : 1 = false;  // True iff the destructor was declared with 'constexpr'
	bool is_inline_ : 1 = false;  // True if the destructor has C++ inline semantics
	bool was_defaulted_on_first_declaration_ : 1 = false;
	bool has_template_body_ : 1 = false;  // True when template_body_position_ is valid
	std::optional<ExpressionHandle> noexcept_expression_; // For explicit noexcept(expr)
	const TemplateEnvironmentSnapshotNode* outer_template_environment_snapshot_node_{};
	TemplateParamNameVector outer_template_param_names_;
	TemplateArgInfoVector outer_template_args_;
	BodyStateTag body_state_tag_ = BodyStateTag::NotMaterialized;
	mutable AstOwnershipPhase ownership_phase_ = AstOwnershipPhase::ConcreteMaterialized;
	StringHandle substitution_failure_reason_;  // Populated iff body_state_tag_ == FailedSubstitution
	SaveHandle template_body_position_;  // Saved position for deferred template body replay
	StringHandle lazy_member_registry_key_;
};

// Anonymous union member information - stored during parsing, processed during layout
struct AnonymousUnionMemberInfo {
	StringHandle member_name;			  // Name of the union member
	size_t member_index_in_ast;			  // Index of the injected member in StructDeclarationNode::members()
	TypeIndex type_index;				  // Compatibility base/category/layout handle
	TypeId canonical_type_id{};		  // Complete declared type when canonical import supports it
	size_t member_size;					// Size in bytes (including array size if applicable)
	size_t member_alignment;			 // Alignment requirement in bytes
	std::optional<size_t> bitfield_width; // Width in bits for bitfield members
	std::optional<ASTNode> default_initializer;
	size_t referenced_size_bits;		 // Size in bits of referenced type (for references)
	ReferenceQualifier reference_qualifier = ReferenceQualifier::None;  // None, LValueReference, or RValueReference
	bool is_array;					   // True if member is an array
	std::vector<size_t> array_dimensions; // Dimension sizes for multidimensional arrays (e.g., {3, 3} for int[3][3])
	CVQualifier member_cv_qualifier = CVQualifier::None;
	// C++20 [dcl.ptr]/1: true when a parenthesized declarator bound these
	// dimensions inside the pointer (T (*m)[N]); is_array stays false.
	bool pointee_array_declarator = false;
	int pointer_depth;				   // Pointer indirection level

	// Convenience helpers
	bool is_reference() const { return reference_qualifier != ReferenceQualifier::None; }
	bool is_rvalue_reference() const { return reference_qualifier == ReferenceQualifier::RValueReference; }

	AnonymousUnionMemberInfo(StringHandle name, size_t ast_index, TypeIndex tidx, size_t size, size_t align, TypeId canonical_id, std::optional<size_t> bitfield_w,
		std::optional<ASTNode> initializer, size_t ref_size_bits, ReferenceQualifier ref_qual, bool is_arr, bool member_pointee_array_declarator,
		int ptr_depth, std::vector<size_t> arr_dims, CVQualifier member_cv)
		: member_name(name), member_index_in_ast(ast_index), type_index(tidx), canonical_type_id(canonical_id), member_size(size),
		  member_alignment(align), bitfield_width(bitfield_w), default_initializer(std::move(initializer)),
		  referenced_size_bits(ref_size_bits), reference_qualifier(ref_qual),
		  is_array(is_arr), array_dimensions(std::move(arr_dims)), member_cv_qualifier(member_cv),
		  pointee_array_declarator(member_pointee_array_declarator),
		  pointer_depth(ptr_depth) {}
};

// Anonymous union information - groups all members that should share the same offset
struct AnonymousUnionInfo {
	size_t member_index_in_ast;	// Index in members_ vector where this union appears
	std::vector<AnonymousUnionMemberInfo> union_members;
	bool is_union;  // true for union (anonymous struct would be false, but not yet implemented)
	std::optional<size_t> parent_group_index; // Enclosing union group when this one is nested

	AnonymousUnionInfo(size_t index, bool is_u) : member_index_in_ast(index), is_union(is_u) {}

	size_t firstVariantIndex() const {
		return union_members.empty() ? std::numeric_limits<size_t>::max() : union_members.front().member_index_in_ast;
	}
};

// Group markers are registered before their children, so one pass finds each storage root.
inline std::vector<size_t> resolveAnonymousUnionGroupRoots(std::span<const AnonymousUnionInfo> groups) {
	std::vector<size_t> roots;
	roots.reserve(groups.size());
	for (size_t group_index = 0; group_index < groups.size(); ++group_index) {
		const auto parent = groups[group_index].parent_group_index;
		if (parent.has_value() && *parent >= group_index) {
			throw InternalError("Invalid nested anonymous union parent group");
		}
		roots.push_back(parent.has_value() ? roots[*parent] : group_index);
	}
	return roots;
}

// Struct member with access specifier
struct StructMemberDecl {
	ASTNode declaration;
	AccessSpecifier access;
	std::optional<ASTNode> default_initializer;	// C++11 default member initializer
	std::optional<size_t> bitfield_width;
	std::optional<ASTNode> bitfield_width_expr;	// Deferred bitfield width for template non-type params
	bool is_no_unique_address = false;

	StructMemberDecl(ASTNode decl, AccessSpecifier acc, std::optional<ASTNode> init,
					 std::optional<size_t> width, bool no_unique_address)
		: declaration(decl), access(acc), default_initializer(init), bitfield_width(width),
		  bitfield_width_expr(std::nullopt), is_no_unique_address(no_unique_address) {}
};

// Struct member function with access specifier
struct StructMemberFunctionDecl {
	ASTNode function_declaration;  // FunctionDeclarationNode, ConstructorDeclarationNode, or DestructorDeclarationNode
	AccessSpecifier access;
	bool is_constructor;
	bool is_destructor;
	OverloadableOperator operator_kind;	// None for non-operators; non-None implies operator overload

	// Virtual function support (Phase 2)
	bool is_virtual = false;		 // True if declared with 'virtual' keyword
	bool is_pure_virtual = false;	  // True if pure virtual (= 0)
	bool is_override = false;		  // True if declared with 'override' keyword
	bool is_final = false;		   // True if declared with 'final' keyword

	// Cv/ref qualifiers for member functions.
	CVQualifier cv_qualifier = CVQualifier::None;
	ReferenceQualifier ref_qualifier = ReferenceQualifier::None;

	// noexcept tracking for type traits
	bool is_noexcept = false;		  // True if declared noexcept (e.g., void foo() noexcept)

	bool is_const() const { return (static_cast<uint8_t>(cv_qualifier) & static_cast<uint8_t>(CVQualifier::Const)) != 0; }
	bool is_volatile() const { return (static_cast<uint8_t>(cv_qualifier) & static_cast<uint8_t>(CVQualifier::Volatile)) != 0; }

	// Return the identifier name from the underlying function declaration AST node.
	// For regular functions this is the lexical name; for conversion-operator stubs
	// created during template instantiation this is the original template name.
	StringHandle getName() const {
		if (const FunctionDeclarationNode* fn = get_function_decl_node(function_declaration))
			return fn->decl_node().identifier_token().handle();
		if (function_declaration.is<ConstructorDeclarationNode>())
			return function_declaration.as<ConstructorDeclarationNode>().name();
		if (function_declaration.is<DestructorDeclarationNode>())
			return function_declaration.as<DestructorDeclarationNode>().name();
		return StringHandle{};
	}

	StructMemberFunctionDecl(ASTNode func_decl, AccessSpecifier acc, bool is_ctor = false, bool is_dtor = false,
							 OverloadableOperator op_kind = OverloadableOperator::None)
		: function_declaration(func_decl), access(acc), is_constructor(is_ctor), is_destructor(is_dtor),
		  operator_kind(op_kind) {}
};

// Friend declaration node
class FriendDeclarationNode;

void journalFriendDeclarationRewrite(FriendDeclarationNode& node);

class FriendDeclarationNode {
public:
	// Friend class declaration: friend class ClassName;
	explicit FriendDeclarationNode(FriendKind kind, StringHandle name)
		: kind_(kind), name_(name) {}

	// Friend member function declaration: friend void ClassName::functionName();
	FriendDeclarationNode(FriendKind kind, StringHandle name, StringHandle class_name)
		: kind_(kind), name_(name), class_name_(class_name) {}

	FriendKind kind() const { return kind_; }
	StringHandle name() const { return name_; }
	StringHandle class_name() const { return class_name_; }
	void set_class_declaration(
		const StructDeclarationNode* class_declaration) {
		journalFriendDeclarationRewrite(*this);
		class_declaration_ = class_declaration;
	}
	const StructDeclarationNode* class_declaration() const {
		return class_declaration_;
	}
	void set_class_template_arguments(
		TemplateArgumentVector template_arguments) {
		journalFriendDeclarationRewrite(*this);
		class_template_arguments_ = std::move(template_arguments);
	}
	std::span<const TemplateTypeArg> class_template_arguments() const {
		return class_template_arguments_;
	}
	void set_class_template_name(StringHandle template_name) {
		journalFriendDeclarationRewrite(*this);
		class_template_name_ = template_name;
	}
	StringHandle class_template_name() const {
		return class_template_name_;
	}
	void set_class_type_index(TypeIndex type_index) {
		journalFriendDeclarationRewrite(*this);
		class_type_index_ = type_index;
	}
	TypeIndex class_type_index() const {
		return class_type_index_;
	}
	void set_class_template_decl_id(TemplateDeclId template_decl_id) {
		journalFriendDeclarationRewrite(*this);
		class_template_decl_id_ = template_decl_id;
	}
	TemplateDeclId class_template_decl_id() const {
		return class_template_decl_id_;
	}

	// For friend functions, store the function declaration
	void set_function_declaration(ASTNode decl) {
		journalFriendDeclarationRewrite(*this);
		function_decl_ = decl;
	}
	const std::optional<ASTNode>& function_declaration() const { return function_decl_; }

private:
	FriendKind kind_;
	StringHandle name_;			// Function or class name
	StringHandle class_name_;	  // For member functions: the class name
	const StructDeclarationNode* class_declaration_ = nullptr;
	TemplateArgumentVector class_template_arguments_;
	StringHandle class_template_name_{};
	TypeIndex class_type_index_{};
	TemplateDeclId class_template_decl_id_{};
	std::optional<ASTNode> function_decl_;  // For friend functions
};

// Type alias declaration (using alias = type;)
struct TypeAliasDecl {
	StringHandle alias_name;	 // The alias name
	ASTNode type_node;			   // TypeSpecifierNode representing the aliased type
	std::vector<ASTNode> array_dimensions; // Original array dimension expressions for dependent aliases
	AccessSpecifier access;		// Access specifier (public/private/protected)

	TypeAliasDecl(StringHandle name, ASTNode type, AccessSpecifier acc)
		: alias_name(name), type_node(type), access(acc) {}

	TypeAliasDecl(StringHandle name, ASTNode type, std::vector<ASTNode> dims, AccessSpecifier acc)
		: alias_name(name), type_node(type), array_dimensions(std::move(dims)), access(acc) {}
};

// Static member declaration (for AST storage in templates/partial specializations)
struct StaticMemberDecl {
	StringHandle name;			   // The member name
	std::optional<ASTNode> declaration; // Original declaration AST for template substitution
	TypeIndex type_index;		  // Type index for user-defined types (TypeCategory embedded)
	size_t size;				  // Size in bytes
	size_t alignment;			  // Alignment requirement
	AccessSpecifier access;		// Access specifier (public/private/protected)
	std::optional<ASTNode> initializer;	// AST node for initializer expression (e.g., sizeof(T)), used for template parameter substitution during instantiation
	CVQualifier cv_qualifier = CVQualifier::None;  // CV qualifiers (const, volatile)
	ReferenceQualifier reference_qualifier = ReferenceQualifier::None;  // None, LValueReference (&), or RValueReference (&&)
	bool is_array = false;
	std::vector<size_t> array_dimensions;
	// C++20 [dcl.ptr]/1: true when a parenthesized declarator bound these
	// dimensions inside the pointer (T (*m)[N]); is_array stays false.
	bool pointee_array_declarator = false;
	int pointer_depth = 0;		   // Pointer indirection level (e.g., int* = 1, int** = 2)
	bool is_constexpr = false;
	std::optional<SaveHandle> initializer_position; // Saved lexer position at '=' or '{' for lazy replay
	TemplateDefinitionLookupContext initializer_definition_lookup_context;

	// Returns the legacy Type enum derived from the embedded TypeCategory.
	TypeCategory memberType() const { return type_index.category(); }

	StaticMemberDecl(StringHandle name_, TypeIndex type_index_, size_t size_, size_t alignment_,
					 AccessSpecifier access_, std::optional<ASTNode> initializer_, CVQualifier cv_qual_,
					 ReferenceQualifier ref_qual_, int ptr_depth_)
		: name(name_), type_index(type_index_), size(size_), alignment(alignment_),
		  access(access_), initializer(initializer_), cv_qualifier(cv_qual_),
		  reference_qualifier(ref_qual_), pointer_depth(ptr_depth_) {}

	void setArrayInfo(bool is_arr, std::vector<size_t> dims) {
		is_array = is_arr;
		array_dimensions = std::move(dims);
	}

	void setArrayInfo(bool is_arr, std::span<const size_t> dims) {
		is_array = is_arr;
		array_dimensions.assign(dims.begin(), dims.end());
	}

	void setPointeeArrayDeclarator(bool member_pointee_array_declarator) {
		pointee_array_declarator = member_pointee_array_declarator;
	}

	void setDeclaration(ASTNode decl) {
		declaration = std::move(decl);
	}

	bool hasInitializerPosition() const { return initializer_position.has_value(); }
	SaveHandle initializerPosition() const { return *initializer_position; }
	void setInitializerPosition(SaveHandle pos) { initializer_position = pos; }
	bool hasInitializerDefinitionLookupContext() const { return initializer_definition_lookup_context.is_valid(); }
	const TemplateDefinitionLookupContext& initializerDefinitionLookupContext() const { return initializer_definition_lookup_context; }
	void setInitializerDefinitionLookupContext(const TemplateDefinitionLookupContext& context) {
		initializer_definition_lookup_context = context;
	}
	void setIsConstexpr(bool value) { is_constexpr = value; }
};

// A class-scope using-declaration that names a member of a base class. The
// target TypeIndex is invalid when the base spelling is dependent; the source
// base-declaration ordinal survives instantiation and identifies the concrete
// base by declaration order.
struct ClassUsingDeclaration {
	static constexpr uint16_t NoTargetBaseOrdinal = 0xFFFF;

	StringHandle target_name;
	StringHandle member_name;
	TypeIndex target_type_index{};
	uint16_t target_base_ordinal = NoTargetBaseOrdinal;
	AccessSpecifier access = AccessSpecifier::Public;
};

inline bool classUsingDeclarationTargetsBase(const ClassUsingDeclaration& declaration, const BaseClassSpecifier& base, size_t base_index) {
	if (declaration.target_type_index.is_valid()) {
		return declaration.target_type_index == base.type_index;
	}
	if (declaration.target_base_ordinal == ClassUsingDeclaration::NoTargetBaseOrdinal) {
		return false;
	}
	return declaration.target_base_ordinal == (base.source_ordinal == BaseClassSpecifier::NoSourceOrdinal ? base_index : base.source_ordinal);
}

inline size_t classUsingDeclarationBaseOffset(const StructTypeInfo& owner, const BaseClassSpecifier& base) {
	if (!base.is_virtual) {
		return base.offset;
	}
	for (const BaseClassSpecifier& virtual_base : owner.virtual_bases) {
		if (virtual_base.type_index == base.type_index) {
			return virtual_base.offset;
		}
	}
	return base.offset;
}

// Resolve the base(s) nominated by one using-declaration. Resolved target
// types may name an indirect base, so walk the reachable base graph by type
// identity; dependent targets keep the source declaration ordinal.
template <typename Visitor>
bool visitClassUsingDeclarationTargets(const StructTypeInfo& owner, const ClassUsingDeclaration& declaration, Visitor&& visitor) {
	if (!declaration.target_type_index.is_valid()) {
		bool found_target = false;
		for (size_t base_index = 0; base_index < owner.base_classes.size(); ++base_index) {
			const BaseClassSpecifier& base = owner.base_classes[base_index];
			if (!classUsingDeclarationTargetsBase(declaration, base, base_index)) {
				continue;
			}
			if (const StructTypeInfo* base_info = tryGetStructTypeInfo(base.type_index)) {
				visitor(*base_info, classUsingDeclarationBaseOffset(owner, base));
				found_target = true;
			}
		}
		return found_target;
	}

	bool found_target = false;
	for (size_t base_index = 0; base_index < owner.base_classes.size(); ++base_index) {
		const BaseClassSpecifier& base = owner.base_classes[base_index];
		if (!classUsingDeclarationTargetsBase(declaration, base, base_index)) {
			continue;
		}
		if (const StructTypeInfo* base_info = tryGetStructTypeInfo(base.type_index)) {
			visitor(*base_info, classUsingDeclarationBaseOffset(owner, base));
			found_target = true;
		}
	}
	if (found_target) {
		return true;
	}

	TemplateVector<const StructTypeInfo*, 8> pending;
	TemplateVector<size_t, 8> pending_offsets;
	TemplateVector<const StructTypeInfo*, 8> visited;
	for (const BaseClassSpecifier& base : owner.base_classes) {
		if (const StructTypeInfo* base_info = tryGetStructTypeInfo(base.type_index)) {
			pending.push_back(base_info);
			pending_offsets.push_back(classUsingDeclarationBaseOffset(owner, base));
		}
	}
	while (!pending.empty()) {
		const StructTypeInfo* current = pending.back();
		const size_t current_offset = pending_offsets.back();
		pending.pop_back();
		pending_offsets.pop_back();
		if (current == nullptr || std::ranges::find(visited, current) != visited.end()) {
			continue;
		}
		visited.push_back(current);
		for (const BaseClassSpecifier& base : current->base_classes) {
			const size_t offset = current_offset + classUsingDeclarationBaseOffset(*current, base);
			const StructTypeInfo* base_info = tryGetStructTypeInfo(base.type_index);
			if (base.type_index == declaration.target_type_index) {
				if (base_info != nullptr) {
					visitor(*base_info, offset);
					found_target = true;
				}
				continue;
			}
			if (base_info != nullptr) {
				pending.push_back(base_info);
				pending_offsets.push_back(offset);
			}
		}
	}
	return found_target;
}

void journalStructDeclarationRewrite(StructDeclarationNode& node);

class StructDeclarationNode {
public:
	explicit StructDeclarationNode(StringHandle name, bool is_class = false, bool is_union = false)
		: name_(name), is_class_(is_class), is_union_(is_union) {}

	StringHandle name() const { return name_; }
	StringHandle semantic_name() const {
		return semantic_name_.isValid() ? semantic_name_ : name_;
	}
	void set_semantic_name(StringHandle semantic_name) {
		journalStructDeclarationRewrite(*this);
		semantic_name_ = semantic_name;
	}
	void set_injected_class_pattern_declaration(
		const StructDeclarationNode* pattern_declaration) {
		journalStructDeclarationRewrite(*this);
		injected_class_pattern_declaration_ = pattern_declaration;
	}
	const StructDeclarationNode* injected_class_pattern_declaration() const {
		return injected_class_pattern_declaration_;
	}
	std::span<const StructMemberDecl> members() const { return members_; }
	std::span<const StructMemberFunctionDecl> member_functions() const { return member_functions_; }
	std::vector<StructMemberFunctionDecl>& member_functions() {
		journalStructDeclarationRewrite(*this);
		return member_functions_;
	}
	std::span<const BaseClassSpecifier> base_classes() const { return base_classes_; }
	std::span<const ClassUsingDeclaration> class_using_declarations() const { return class_using_declarations_; }
	void add_class_using_declaration(StringHandle target_name, StringHandle member_name, TypeIndex target_type_index, uint16_t target_base_ordinal,
		AccessSpecifier access) {
		for (const ClassUsingDeclaration& existing : class_using_declarations_) {
			if (existing.target_name == target_name && existing.member_name == member_name &&
				existing.target_type_index == target_type_index && existing.target_base_ordinal == target_base_ordinal &&
				existing.access == access) {
				return;
			}
		}
		journalStructDeclarationRewrite(*this);
		class_using_declarations_.push_back({target_name, member_name, target_type_index, target_base_ordinal, access});
	}
	std::span<const DeferredBaseClassSpecifier> deferred_base_classes() const { return deferred_base_classes_; }
	std::span<const DeferredTemplateBaseClassSpecifier> deferred_template_base_classes() const { return deferred_template_base_classes_; }
	bool is_class() const { return is_class_; }
	bool is_union() const { return is_union_; }
	bool is_final() const { return is_final_; }
	void set_is_final(bool final) {
		journalStructDeclarationRewrite(*this);
		is_final_ = final;
	}
	bool is_forward_declaration() const { return is_forward_declaration_; }
	void set_is_forward_declaration(bool value) {
		journalStructDeclarationRewrite(*this);
		is_forward_declaration_ = value;
	}
	bool is_local_class() const { return is_local_class_; }
	void set_is_local_class(bool value) {
		journalStructDeclarationRewrite(*this);
		is_local_class_ = value;
	}
	AccessSpecifier default_access() const {
		return is_class_ ? AccessSpecifier::Private : AccessSpecifier::Public;
	}

	void add_member(const ASTNode& member, AccessSpecifier access, std::optional<ASTNode> default_initializer = std::nullopt,
					std::optional<size_t> bitfield_width = std::nullopt,
					std::optional<ASTNode> bitfield_width_expr = std::nullopt) {
		add_member(member, access, std::move(default_initializer), bitfield_width, std::move(bitfield_width_expr), false);
	}

	void add_member(const ASTNode& member, AccessSpecifier access, std::optional<ASTNode> default_initializer,
					std::optional<size_t> bitfield_width,
					std::optional<ASTNode> bitfield_width_expr,
					bool is_no_unique_address) {
		journalStructDeclarationRewrite(*this);
		members_.emplace_back(member, access, std::move(default_initializer), bitfield_width, is_no_unique_address);
		members_.back().bitfield_width_expr = std::move(bitfield_width_expr);
	}

	void add_base_class(std::string_view base_name, TypeIndex base_type_index, AccessSpecifier access, bool is_virtual = false, bool is_deferred = false) {
		journalStructDeclarationRewrite(*this);
		base_classes_.emplace_back(base_name, base_type_index, access, is_virtual, 0, is_deferred);
	}

	void add_deferred_base_class(
		ASTNode decltype_expr,
		AccessSpecifier access,
		bool is_virtual,
		std::optional<SaveHandle> replay_position,
		const TemplateDefinitionLookupContext& replay_definition_lookup_context,
		TemplateReplayParameterState replay_template_parameters) {
		journalStructDeclarationRewrite(*this);
		deferred_base_classes_.emplace_back(
			std::move(decltype_expr),
			access,
			is_virtual,
			replay_position,
			replay_definition_lookup_context,
			std::move(replay_template_parameters));
	}

	void add_deferred_template_base_class(StringHandle base_template_name,
										  std::vector<TemplateArgumentNodeInfo> args,
										  std::vector<QualifiedTypeMemberAccess> member_type_chain,
										  AccessSpecifier access,
										  bool is_virtual,
										  bool is_pack_expansion,
										  std::optional<SaveHandle> replay_position,
										  const TemplateDefinitionLookupContext& replay_definition_lookup_context,
										  TemplateReplayParameterState replay_template_parameters) {
		journalStructDeclarationRewrite(*this);
		deferred_template_base_classes_.emplace_back(
			base_template_name,
			std::move(args),
			std::move(member_type_chain),
			access,
			is_virtual,
			is_pack_expansion,
			replay_position,
			replay_definition_lookup_context,
			std::move(replay_template_parameters));
	}

	void add_member_function(ASTNode function_decl, AccessSpecifier access,
							 bool is_virtual = false, bool is_pure_virtual = false,
							 bool is_override = false, bool is_final = false,
							 CVQualifier cv_qualifier = CVQualifier::None) {
		journalStructDeclarationRewrite(*this);
		auto& func_decl = member_functions_.emplace_back(function_decl, access, false, false);
		func_decl.is_virtual = is_virtual;
		func_decl.is_pure_virtual = is_pure_virtual;
		func_decl.is_override = is_override;
		func_decl.is_final = is_final;
		func_decl.cv_qualifier = cv_qualifier;
		// Extract noexcept from the underlying function declaration node (may be wrapped in TemplateFunctionDeclarationNode)
		if (const auto* fn = get_function_decl_node(function_decl)) {
			func_decl.is_noexcept = fn->is_noexcept();
			func_decl.ref_qualifier = fn->function_reference_qualifier();
		}
	}

	void add_constructor(ASTNode constructor_decl, AccessSpecifier access) {
		journalStructDeclarationRewrite(*this);
		auto& declaration = constructor_decl.as<ConstructorDeclarationNode>();
		declaration.set_access(access);
		auto& ctor = member_functions_.emplace_back(constructor_decl, access, true, false);
		// Extract noexcept from the constructor declaration node
		ctor.is_noexcept = declaration.is_noexcept();
	}

	void add_destructor(ASTNode destructor_decl, AccessSpecifier access, bool is_virtual = false) {
		journalStructDeclarationRewrite(*this);
		auto& dtor_decl = member_functions_.emplace_back(destructor_decl, access, false, true);
		dtor_decl.is_virtual = is_virtual;
		// Extract noexcept from the destructor declaration node
		dtor_decl.is_noexcept = destructor_decl.as<DestructorDeclarationNode>().is_noexcept();
	}

	void add_operator_overload(OverloadableOperator operator_kind, ASTNode function_decl, AccessSpecifier access,
							   bool is_virtual = false, bool is_pure_virtual = false,
							   bool is_override = false, bool is_final = false,
							   CVQualifier cv_qualifier = CVQualifier::None) {
		journalStructDeclarationRewrite(*this);
		auto& func_decl = member_functions_.emplace_back(function_decl, access, false, false, operator_kind);
		func_decl.is_virtual = is_virtual;
		func_decl.is_pure_virtual = is_pure_virtual;
		func_decl.is_override = is_override;
		func_decl.is_final = is_final;
		func_decl.cv_qualifier = cv_qualifier;
		// Extract noexcept from the underlying function declaration node (may be wrapped in TemplateFunctionDeclarationNode)
		if (const auto* fn = get_function_decl_node(function_decl)) {
			func_decl.is_noexcept = fn->is_noexcept();
			func_decl.ref_qualifier = fn->function_reference_qualifier();
		}
	}

	// Friend declaration support
	void add_friend(ASTNode friend_decl) {
		journalStructDeclarationRewrite(*this);
		friend_declarations_.push_back(friend_decl);
	}

	std::span<const ASTNode> friend_declarations() const {
		return friend_declarations_;
	}

	// Nested class support
	void add_nested_class(ASTNode nested_class) {
		journalStructDeclarationRewrite(*this);
		if (nested_class.is<StructDeclarationNode>()) {
			nested_class.as<StructDeclarationNode>().set_enclosing_class(this);
		}
		nested_classes_.push_back(nested_class);
	}

	std::span<const ASTNode> nested_classes() const {
		return nested_classes_;
	}
	std::span<ASTNode> nested_classes() {
		journalStructDeclarationRewrite(*this);
		return nested_classes_;
	}

	// Type alias support
	void add_type_alias(StringHandle alias_name, ASTNode type_node, AccessSpecifier access) {
		journalStructDeclarationRewrite(*this);
		type_aliases_.emplace_back(alias_name, type_node, access);
	}

	void add_type_alias(StringHandle alias_name, ASTNode type_node, std::vector<ASTNode> array_dimensions, AccessSpecifier access) {
		journalStructDeclarationRewrite(*this);
		type_aliases_.emplace_back(alias_name, type_node, std::move(array_dimensions), access);
	}

	std::span<const TypeAliasDecl> type_aliases() const {
		return type_aliases_;
	}

	// Static member support (for template/partial specialization AST storage)
	void addStaticMember(StringHandle name, TypeIndex type_index, size_t size, size_t alignment,
						   AccessSpecifier access, std::optional<ASTNode> initializer, CVQualifier cv_qual,
						   ReferenceQualifier ref_qual, int ptr_depth, bool is_array, std::span<const size_t> array_dimensions,
						   std::optional<ASTNode> declaration,
						   std::optional<SaveHandle> initializer_position, bool is_constexpr) {
		addStaticMemberImpl(name, std::move(declaration), type_index, size, alignment, access, initializer, cv_qual, ref_qual, ptr_depth,
							is_array, array_dimensions, initializer_position, TemplateDefinitionLookupContext{}, is_constexpr);
	}

	void addStaticMember(StringHandle name, TypeIndex type_index, size_t size, size_t alignment,
						   AccessSpecifier access, std::optional<ASTNode> initializer, CVQualifier cv_qual,
						   ReferenceQualifier ref_qual, int ptr_depth, bool is_array, std::span<const size_t> array_dimensions,
						   std::optional<ASTNode> declaration,
						   std::optional<SaveHandle> initializer_position,
						   const TemplateDefinitionLookupContext& initializer_definition_lookup_context,
						   bool is_constexpr) {
		addStaticMemberImpl(name, std::move(declaration), type_index, size, alignment, access, initializer, cv_qual, ref_qual, ptr_depth,
							is_array, array_dimensions, initializer_position, initializer_definition_lookup_context, is_constexpr);
	}

private:
	void addStaticMemberImpl(StringHandle name, std::optional<ASTNode> declaration, TypeIndex type_index, size_t size, size_t alignment,
							 AccessSpecifier access, std::optional<ASTNode> initializer, CVQualifier cv_qual,
							 ReferenceQualifier ref_qual, int ptr_depth, bool is_array, std::span<const size_t> array_dimensions,
							 std::optional<SaveHandle> initializer_position,
							 const TemplateDefinitionLookupContext& initializer_definition_lookup_context,
							 bool is_constexpr) {
		journalStructDeclarationRewrite(*this);
		static_members_.emplace_back(name, type_index, size, alignment, access, initializer, cv_qual, ref_qual, ptr_depth);
		if (declaration.has_value()) {
			static_members_.back().setDeclaration(std::move(*declaration));
		}
		static_members_.back().setArrayInfo(is_array, array_dimensions);
		if (initializer_position.has_value()) {
			static_members_.back().setInitializerPosition(*initializer_position);
		}
		static_members_.back().setInitializerDefinitionLookupContext(initializer_definition_lookup_context);
		static_members_.back().setIsConstexpr(is_constexpr);
	}

public:
	std::span<const StaticMemberDecl> static_members() const {
		return static_members_;
	}

	// Anonymous union support
	size_t add_anonymous_union_marker(size_t member_index, bool is_union) {
		journalStructDeclarationRewrite(*this);
		anonymous_unions_.emplace_back(member_index, is_union);
		return anonymous_unions_.size() - 1;
	}

	// Add a member to an explicitly identified anonymous union group.
	void add_anonymous_union_member(size_t group_index, size_t member_index_in_ast, StringHandle member_name, TypeIndex type_index,
		size_t member_size, size_t member_alignment, std::optional<size_t> bitfield_width, TypeId canonical_type_id,
		std::optional<ASTNode> default_initializer, size_t referenced_size_bits, ReferenceQualifier reference_qualifier, bool is_array,
		bool pointee_array_declarator, int pointer_depth, std::vector<size_t> array_dimensions, CVQualifier member_cv_qualifier) {
		journalStructDeclarationRewrite(*this);
		if (group_index >= anonymous_unions_.size()) {
			throw InternalError("Anonymous union member added before its group marker");
		}
		anonymous_unions_[group_index].union_members.emplace_back(
			member_name, member_index_in_ast, type_index, member_size, member_alignment,
			canonical_type_id,
			bitfield_width, std::move(default_initializer), referenced_size_bits, reference_qualifier, is_array,
			pointee_array_declarator,
			pointer_depth,
			std::move(array_dimensions),
			member_cv_qualifier);
	}

	void set_anonymous_union_parent_group(size_t group_index, size_t parent_group_index) {
		journalStructDeclarationRewrite(*this);
		if (group_index >= anonymous_unions_.size() || parent_group_index >= anonymous_unions_.size() ||
			group_index == parent_group_index) {
			throw InternalError("Invalid anonymous union parent group");
		}
		anonymous_unions_[group_index].parent_group_index = parent_group_index;
	}

	std::span<const AnonymousUnionInfo> anonymous_unions() const {
		return anonymous_unions_;
	}

	void set_enclosing_class(StructDeclarationNode* enclosing) {
		journalStructDeclarationRewrite(*this);
		enclosing_class_ = enclosing;
	}

	StructDeclarationNode* enclosing_class() const {
		return enclosing_class_;
	}

	// Deleted special member function tracking
	void mark_deleted_default_constructor() {
		journalStructDeclarationRewrite(*this);
		has_deleted_default_constructor_ = true;
	}
	void mark_deleted_copy_constructor() {
		journalStructDeclarationRewrite(*this);
		has_deleted_copy_constructor_ = true;
	}
	void mark_deleted_move_constructor() {
		journalStructDeclarationRewrite(*this);
		has_deleted_move_constructor_ = true;
	}

	bool has_deleted_default_constructor() const { return has_deleted_default_constructor_; }
	bool has_deleted_copy_constructor() const { return has_deleted_copy_constructor_; }
	bool has_deleted_move_constructor() const { return has_deleted_move_constructor_; }
	bool hasDeletedDestructor() const { return has_deleted_destructor_; }
	void markDestructorDeleted() {
		journalStructDeclarationRewrite(*this);
		has_deleted_destructor_ = true;
	}

	DeletedConstructorFlags deletedSpecialMemberFlags() const {
		DeletedConstructorFlags flags = DeletedConstructorFlags::None;
		if (has_deleted_default_constructor_) {
			flags |= DeletedConstructorFlags::Default;
		}
		if (has_deleted_copy_constructor_) {
			flags |= DeletedConstructorFlags::Copy;
		}
		if (has_deleted_move_constructor_) {
			flags |= DeletedConstructorFlags::Move;
		}
		return flags;
	}

	bool is_nested() const {
		return enclosing_class_ != nullptr;
	}

	// Get fully qualified name (e.g., "Outer::Inner")
	StringHandle qualified_name() const {
		if (enclosing_class_) {
			return StringTable::getOrInternStringHandle(StringBuilder().append(enclosing_class_->qualified_name()).append("::"sv).append(name_).commit());
		}
		return name_;
	}

	// Deferred static_assert support (for templates)
	void add_deferred_static_assert(
		ASTNode condition_expr, StringHandle message, StringHandle condition_text) {
		journalStructDeclarationRewrite(*this);
		deferred_static_asserts_.emplace_back(condition_expr, message, condition_text);
	}

	std::span<const DeferredStaticAssert> deferred_static_asserts() const {
		return deferred_static_asserts_;
	}

	// ── Struct-level body-state (parallel to FunctionDeclarationNode::BodyStateTag) ──
	//   NotMaterialized   — freshly constructed; not yet instantiated.
	//   ShapeOnly         — type layout/signatures computed under ShapeOnly mode;
	//                       member function bodies have NOT been materialised.
	//   Materialized      — full instantiation committed (HardUse / SoftProbe path).
	//   FailedSubstitution — substitution failed; node must not be re-probed.
	enum class StructBodyStateTag : uint8_t {
		NotMaterialized = 0,
		ShapeOnly = 1,
		Materialized = 2,
		FailedSubstitution = 3,
	};

	StructBodyStateTag struct_body_state_tag() const { return struct_body_state_tag_; }

	bool is_shape_only() const { return struct_body_state_tag_ == StructBodyStateTag::ShapeOnly; }
	bool is_materialized() const { return struct_body_state_tag_ == StructBodyStateTag::Materialized; }
	bool is_failed_substitution() const { return struct_body_state_tag_ == StructBodyStateTag::FailedSubstitution; }

	// Returns true when a cached ShapeOnly instantiation must be upgraded to a full
	// materialized instantiation for the current request.
	bool needs_shape_only_upgrade(bool current_wants_full) const {
		return current_wants_full && struct_body_state_tag_ == StructBodyStateTag::ShapeOnly;
	}

	// True when a full instantiation should still be performed (i.e. the struct
	// has not yet been fully committed or fatally failed).
	bool needs_body_materialization() const {
		return struct_body_state_tag_ == StructBodyStateTag::NotMaterialized ||
			   struct_body_state_tag_ == StructBodyStateTag::ShapeOnly;
	}

	void mark_shape_only() {
		assert(struct_body_state_tag_ == StructBodyStateTag::NotMaterialized);
		journalStructDeclarationRewrite(*this);
		struct_body_state_tag_ = StructBodyStateTag::ShapeOnly;
		ownership_phase_ = AstOwnershipPhase::ParserPattern;
	}

	void mark_materialized() {
		assert(struct_body_state_tag_ == StructBodyStateTag::NotMaterialized ||
			   struct_body_state_tag_ == StructBodyStateTag::ShapeOnly ||
			   struct_body_state_tag_ == StructBodyStateTag::Materialized);
		journalStructDeclarationRewrite(*this);
		struct_body_state_tag_ = StructBodyStateTag::Materialized;
		ownership_phase_ = AstOwnershipPhase::ConcreteMaterialized;
	}

	AstOwnershipPhase ownership_phase() const { return ownership_phase_; }
	void markSemaNormalized() const {
		assert(ownership_phase_ == AstOwnershipPhase::ConcreteMaterialized ||
			ownership_phase_ == AstOwnershipPhase::SemaNormalized);
		journalStructDeclarationRewrite(const_cast<StructDeclarationNode&>(*this));
		ownership_phase_ = AstOwnershipPhase::SemaNormalized;
	}

	void mark_failed_substitution(StringHandle reason) {
		assert(struct_body_state_tag_ == StructBodyStateTag::NotMaterialized ||
			   struct_body_state_tag_ == StructBodyStateTag::ShapeOnly);
		journalStructDeclarationRewrite(*this);
		struct_body_state_tag_ = StructBodyStateTag::FailedSubstitution;
		struct_substitution_failure_reason_ = reason;
	}

	StringHandle struct_substitution_failure_reason() const { return struct_substitution_failure_reason_; }

	template <typename NameContainer, typename ArgContainer>
	void set_outer_template_bindings(const NameContainer& template_param_names, const ArgContainer& template_args) {
		journalStructDeclarationRewrite(*this);
		journalOuterTemplateBindingRewrite(this, outer_template_param_names_, outer_template_args_, outer_template_environment_snapshot_node_);
		outer_template_param_names_.clear();
		outer_template_args_.clear();
		outer_template_param_names_.reserve(template_param_names.size());
		outer_template_args_.reserve(template_args.size());

		for (StringHandle param_name : template_param_names) {
			outer_template_param_names_.push_back(param_name);
		}

		for (const auto& arg : template_args) {
			using ArgT = std::remove_cvref_t<decltype(arg)>;
			if constexpr (std::is_same_v<ArgT, TypeInfo::TemplateArgInfo>) {
				outer_template_args_.push_back(arg);
			} else {
				outer_template_args_.push_back(toTemplateArgInfo(arg));
			}
		}
		outer_template_environment_snapshot_node_ = nullptr;
	}

	void set_outer_template_bindings(const TemplateEnvironmentSnapshotNode* snapshot_node) {
		journalStructDeclarationRewrite(*this);
		journalOuterTemplateBindingRewrite(this, outer_template_param_names_, outer_template_args_, outer_template_environment_snapshot_node_);
		outer_template_environment_snapshot_node_ = snapshot_node;
	}

	bool has_outer_template_bindings() const { return outer_template_environment_snapshot_node_ != nullptr; }
	const TemplateEnvironmentSnapshotNode* outer_template_environment_snapshot() const { return outer_template_environment_snapshot_node_; }
	const TemplateParamNameVector& outer_template_param_names() const { return outer_template_param_names_; }
	const TemplateArgInfoVector& outer_template_args() const { return outer_template_args_; }

	ScopeId lexical_scope_id() const { return lexical_scope_id_; }
	void set_lexical_scope_id(ScopeId scope_id) {
		journalStructDeclarationRewrite(*this);
		lexical_scope_id_ = scope_id;
	}
	bool has_lexical_scope_id() const { return static_cast<bool>(lexical_scope_id_); }

	EntityId entity_id() const { return entity_id_; }
	void set_entity_id(EntityId entity_id) {
		journalStructDeclarationRewrite(*this);
		entity_id_ = entity_id;
	}
	bool has_entity_id() const { return static_cast<bool>(entity_id_); }

	TemplateDeclId template_decl_id() const { return template_decl_id_; }
	void set_template_decl_id(TemplateDeclId template_decl_id) {
		journalStructDeclarationRewrite(*this);
		template_decl_id_ = template_decl_id;
	}
	bool has_template_decl_id() const { return static_cast<bool>(template_decl_id_); }

	// Canonical identity of an explicit (full) specialization: the primary class
	// template whose TemplateSpecialization this declaration specializes. Kept
	// separate from template_decl_id_ so it never affects member lookup or template
	// classification. The specialization's own concrete arguments are read from
	// outer_template_args().
	TemplateDeclId canonical_specialization_owner_template_decl_id() const { return canonical_specialization_owner_template_decl_id_; }
	void set_canonical_specialization_owner_template_decl_id(TemplateDeclId id) {
		journalStructDeclarationRewrite(*this);
		canonical_specialization_owner_template_decl_id_ = id;
	}
	bool has_canonical_specialization_owner() const { return static_cast<bool>(canonical_specialization_owner_template_decl_id_); }
	TypeId published_deferred_alias_target() const { return published_deferred_alias_target_; }
	void publish_deferred_alias_target(TypeId target) const {
		if (published_deferred_alias_target_ == target) {
			return;
		}
		if (!target || published_deferred_alias_target_) {
			throw InternalError("Conflicting canonical target for materialized class alias");
		}
		journalStructDeclarationRewrite(const_cast<StructDeclarationNode&>(*this));
		published_deferred_alias_target_ = target;
	}

	// Parameter substitution identity of a partial pattern, never a class type owner.
	TemplateDeclId partial_specialization_environment() const { return partial_specialization_environment_; }
	void set_partial_specialization_environment(TemplateDeclId environment) {
		journalStructDeclarationRewrite(*this);
		partial_specialization_environment_ = environment;
	}

	// A direct member class-template instantiation keeps its enclosing owner
	// arguments at the head of outer_template_args() and its own template-id
	// arguments in TypeInfo::templateArgs(). The two are not interchangeable:
	// a partial pattern may list fewer parameters than its member primary, so
	// the primary parameter count cannot recover the owner prefix. Record the
	// count explicitly at materialization. Unrecorded (the sentinel) keeps the
	// legacy layout inference for explicit specializations.
	static constexpr uint32_t kNoCanonicalMemberOwnerArgumentCount = UINT32_MAX;
	uint32_t canonical_member_owner_argument_count() const { return canonical_member_owner_argument_count_; }
	bool has_canonical_member_owner_argument_count() const { return canonical_member_owner_argument_count_ != kNoCanonicalMemberOwnerArgumentCount; }
	void set_canonical_member_owner_argument_count(uint32_t count) {
		journalStructDeclarationRewrite(*this);
		canonical_member_owner_argument_count_ = count;
	}

private:
	StringHandle name_;	// Points directly into source text from lexer token
	StringHandle semantic_name_; // Lookup-qualified TypeInfo name for local classes
	const StructDeclarationNode* injected_class_pattern_declaration_ = nullptr;
	std::vector<StructMemberDecl> members_;
	std::vector<StructMemberFunctionDecl> member_functions_;
	std::vector<BaseClassSpecifier> base_classes_;  // Base classes for inheritance
	TemplateVector<ClassUsingDeclaration, 2> class_using_declarations_;
	std::vector<DeferredBaseClassSpecifier> deferred_base_classes_;	// Decltype base classes (for templates)
	std::vector<DeferredTemplateBaseClassSpecifier> deferred_template_base_classes_;	 // Template-dependent base classes
	std::vector<ASTNode> friend_declarations_;  // Friend declarations
	TemplateVector<ASTNode, 2> nested_classes_;  // Nested classes
	std::vector<TypeAliasDecl> type_aliases_;  // Type aliases (using X = Y;)
	std::vector<StaticMemberDecl> static_members_;  // Static members (for templates)
	std::vector<AnonymousUnionInfo> anonymous_unions_;  // Anonymous union tracking info
	StructDeclarationNode* enclosing_class_ = nullptr;  // Enclosing class (if nested)
	bool is_class_ : 1;	// true for class, false for struct
	bool is_union_ : 1;	// true for union, false for struct/class
	bool is_final_ : 1 = false;	// true if declared with 'final' keyword
	bool is_forward_declaration_ : 1 = false;  // true for forward declarations without body
	bool is_local_class_ : 1 = false;
	bool has_deleted_default_constructor_ : 1 = false;  // Track deleted default constructor
	bool has_deleted_copy_constructor_ : 1 = false;		// Track deleted copy constructor
	bool has_deleted_move_constructor_ : 1 = false;		// Track deleted move constructor
	bool has_deleted_destructor_ : 1 = false;
	TemplateDeclId partial_specialization_environment_;
	std::vector<DeferredStaticAssert> deferred_static_asserts_;	// Static_asserts deferred during template definition
	const TemplateEnvironmentSnapshotNode* outer_template_environment_snapshot_node_{};
	TemplateParamNameVector outer_template_param_names_;
	TemplateArgInfoVector outer_template_args_;
	StructBodyStateTag struct_body_state_tag_ = StructBodyStateTag::NotMaterialized;
	mutable AstOwnershipPhase ownership_phase_ = AstOwnershipPhase::ConcreteMaterialized;
	StringHandle struct_substitution_failure_reason_;  // Populated iff struct_body_state_tag_ == FailedSubstitution
	ScopeId lexical_scope_id_;
	EntityId entity_id_;
	TemplateDeclId template_decl_id_;
	TemplateDeclId canonical_specialization_owner_template_decl_id_;
	uint32_t canonical_member_owner_argument_count_ = kNoCanonicalMemberOwnerArgumentCount;
	mutable TypeId published_deferred_alias_target_;
};

void journalTemplateClassDeclarationRewrite(TemplateClassDeclarationNode& node);

// Template class declaration node - represents a class template
class TemplateClassDeclarationNode {
public:
	TemplateClassDeclarationNode() = delete;
	TemplateClassDeclarationNode(TemplateParameterVector template_params,
								 TemplateParamNameViewVector param_names,
								 ASTNode class_decl)
		: template_parameters_(std::move(template_params)), template_param_names_(std::move(param_names)), class_declaration_(class_decl) {}
	const TemplateParameterVector& template_parameters() const { return template_parameters_; }
	TemplateParameterVector& template_parameters() {
		journalTemplateClassDeclarationRewrite(*this);
		return template_parameters_;
	}
	const TemplateParamNameViewVector& template_param_names() const { return template_param_names_; }
	const ASTNode& class_declaration() const { return class_declaration_; }

	// Get the underlying StructDeclarationNode
	StructDeclarationNode& class_decl_node() {
		journalTemplateClassDeclarationRewrite(*this);
		return class_declaration_.as<StructDeclarationNode>();
	}
	const StructDeclarationNode& class_decl_node() const {
		return class_declaration_.as<StructDeclarationNode>();
	}

	TemplateDeclId template_decl_id() const { return template_decl_id_; }
	void set_template_decl_id(TemplateDeclId template_decl_id) {
		journalTemplateClassDeclarationRewrite(*this);
		template_decl_id_ = template_decl_id;
	}
	bool has_template_decl_id() const { return static_cast<bool>(template_decl_id_); }

	// Deferred template body parsing support
	void set_deferred_bodies(std::vector<DeferredTemplateMemberBody> bodies) {
		journalTemplateClassDeclarationRewrite(*this);
		deferred_bodies_ = std::move(bodies);
	}
	std::span<const DeferredTemplateMemberBody> deferred_bodies() const {
		return deferred_bodies_;
	}

private:
	TemplateParameterVector template_parameters_;
	TemplateParamNameViewVector template_param_names_;	 // Parameter names for lookup
	ASTNode class_declaration_;	// StructDeclarationNode
	std::vector<DeferredTemplateMemberBody> deferred_bodies_;  // Member function bodies to parse at instantiation
	TemplateDeclId template_decl_id_;
};
