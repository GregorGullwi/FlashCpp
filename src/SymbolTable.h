#pragma once

#include <unordered_map>
#include <unordered_set>
#include <string_view>
#include <stack>
#include <optional>
#include <span>
#include <vector>
#include <functional>
#include <algorithm>
#include <limits>
#include "InlineVector.h"
#include "AstNodeTypes.h"
#include "Token.h"
#include "StackString.h"
#include "Log.h"
#include "StringBuilder.h"
#include "FrontendIds.h"
#include "ScopeRecord.h"
#include "CompileError.h"
#include "NamespaceRegistry.h"
#include "TemplateRegistry.h"

class FrontendContext;

class SymbolTable;

// Out-of-line in Globals.cpp so SymbolTable.h does not include FrontendContext.h.
void validatePersistentScopeEnter(const SymbolTable& table, ScopeId id, ScopeId parent_id);
void publishPersistentScopeEnter(
	SymbolTable& table,
	ScopeId id,
	ScopeId parent_id,
	ScopeType scope_type,
	uint32_t depth,
	NamespaceHandle namespace_handle);
void publishPersistentScopeCursor(SymbolTable& table, ScopeId current_scope_id);
void resetPersistentScopes(SymbolTable& table);
void bindPersistentScopePublication(SymbolTable& table);
ScopeMetadataView readScopeMetadata(const SymbolTable& table, ScopeId scope_id);
FrontendContext& requirePersistentScopePublicationContext(const SymbolTable& table);

struct ScopeHandle {
	size_t scope_level = 0;
};

struct Scope {
	Scope() = default;
	explicit Scope(StringHandle ns_name) : namespace_name(ns_name) {}

	Scope(Scope&&) noexcept = default;
	Scope& operator=(Scope&&) noexcept = default;
	Scope(const Scope&) = default;
	Scope& operator=(const Scope&) = default;

	// Changed to support function overloading: each name can map to multiple symbols (for overloaded functions)
	// Use string_view keys with a dedicated ChunkedStringAllocator in SymbolTable to avoid copies
	// while ensuring strings remain valid for the lifetime of the symbol table.
	// String views are interned using the symbol table's allocator before being used as keys.
	std::unordered_map<std::string_view, std::vector<ASTNode>> symbols;
	StringHandle namespace_name;	 // Only used for Namespace scopes

	// Using directives: namespaces to search when looking up unqualified names (stored as handles)
	std::vector<NamespaceHandle> using_directive_paths;

	// Using declarations: specific symbols imported from namespaces
	// Maps: local_name -> (namespace_handle, original_name)
	std::unordered_map<std::string_view, std::pair<NamespaceHandle, std::string_view>> using_declarations_handles;

	// Namespace aliases: Maps alias -> target namespace handle
	std::unordered_map<std::string_view, NamespaceHandle> namespace_aliases;
};

// Helper function to extract parameter types from a FunctionDeclarationNode
inline std::vector<TypeIndex> extractParameterTypes(const ASTNode& node) {
	std::vector<TypeIndex> param_types;

	if (!node.is<DeclarationNode>()) {
		return param_types;
	}

	// For function declarations, we need to look up the FunctionDeclarationNode
	// This is a simplified version - in practice, we'd need to traverse the AST
	// to find the associated FunctionDeclarationNode
	return param_types;
}

// Helper function to check if two function signatures match
inline bool signaturesMatch(std::span<const TypeIndex> sig1, std::span<const TypeIndex> sig2) {
	if (sig1.size() != sig2.size()) {
		return false;
	}

	for (size_t i = 0; i < sig1.size(); ++i) {
		if (sig1[i] != sig2[i] || sig1[i].category() != sig2[i].category()) {
			return false;
		}
	}

	return true;
}

// Count the minimum required arguments for a function.
//
// C++ permits a defaulted parameter to be followed by a function parameter pack,
// so we must ignore any trailing pack first and then discount trailing defaults.
inline size_t countMinRequiredArgs(const FunctionDeclarationNode& func) {
	const auto& params = func.parameter_nodes();
	size_t min_required = params.size();
	size_t i = params.size();

	// A trailing function parameter pack may follow a defaulted parameter.
	while (i > 0) {
		if (!params[i - 1].is<DeclarationNode>()) {
			break;
		}
		const auto& param_decl = params[i - 1].as<DeclarationNode>();
		if (!param_decl.is_parameter_pack()) {
			break;
		}
		min_required--;
		--i;
	}

	// Walk the remaining suffix of trailing default arguments.
	while (i > 0) {
		if (!params[i - 1].is<DeclarationNode>()) {
			break;
		}
		const auto& param_decl = params[i - 1].as<DeclarationNode>();
		if (!param_decl.has_default_value()) {
			break;
		}
		min_required--;
		--i;
	}
	return min_required;
}

inline size_t countMaxAcceptedArgs(const FunctionDeclarationNode& func) {
	if (func.is_variadic()) {
		return std::numeric_limits<size_t>::max();
	}
	return func.parameter_nodes().size();
}

inline bool functionAcceptsArgumentCount(
	const FunctionDeclarationNode& func,
	size_t argument_count) {
	return argument_count >= countMinRequiredArgs(func) &&
		argument_count <= countMaxAcceptedArgs(func);
}

namespace SymbolTableDetail {

inline EntityId functionMemberObjectPointerOwner(
	const TypeSpecifierNode& type) {
	if (type.has_ordered_declarator()) {
		const std::span<const DeclaratorComponent> components =
			type.declarator_components();
		if (!components.empty() &&
			components.front().kind == DeclaratorComponentKind::MemberObjectPointer &&
			components.front().member_owner) {
			return components.front().member_owner;
		}
	}
	return type.has_member_class_entity()
		? type.member_class_entity()
		: EntityId{};
}

inline bool functionDeclaratorTypesCompatible(
	const TypeSpecifierNode& first,
	const TypeSpecifierNode& second) {
	if (!first.matches_signature(second) ||
		first.has_function_signature() != second.has_function_signature()) {
		return false;
	}
	const bool first_is_member_object_pointer =
		first.is_member_object_pointer_type();
	const bool second_is_member_object_pointer =
		second.is_member_object_pointer_type();
	if (first_is_member_object_pointer != second_is_member_object_pointer) {
		return false;
	}
	if (first_is_member_object_pointer) {
		const EntityId first_owner = functionMemberObjectPointerOwner(first);
		const EntityId second_owner = functionMemberObjectPointerOwner(second);
		if (!first_owner || first_owner != second_owner) {
			return false;
		}
	}
	return !first.has_function_signature() ||
		FlashCpp::equalFunctionSignatureIdentity(
			first.function_signature(), second.function_signature());
}

inline bool variableTypesCompatible(
	const TypeSpecifierNode& first,
	const TypeSpecifierNode& second) {
	// matches_signature() handles aliases and the base type identity, but it is
	// intentionally permissive for function overloads.  Variables need their
	// complete declared shape to agree as well.
	if (!functionDeclaratorTypesCompatible(first, second) ||
		first.cv_qualifier() != second.cv_qualifier() ||
		first.reference_qualifier() != second.reference_qualifier() ||
		first.has_pointee_array_declarator() != second.has_pointee_array_declarator()) {
		return false;
	}

	if (first.runtime_pointer_depth() != second.runtime_pointer_depth()) {
		return false;
	}
	const auto first_pointers = first.pointer_levels();
	const auto second_pointers = second.pointer_levels();
	if (first_pointers.size() != second_pointers.size()) {
		return false;
	}
	for (size_t index = 0; index < first_pointers.size(); ++index) {
		if (first_pointers[index].cv_qualifier != second_pointers[index].cv_qualifier) {
			return false;
		}
	}

	if (first.is_array() != second.is_array()) {
		return false;
	}
	const bool first_unknown_outer_bound = first.has_unsized_outer_array_dimension();
	const bool second_unknown_outer_bound = second.has_unsized_outer_array_dimension();
	const size_t first_dimension_count = first.array_dimension_count() +
		(first_unknown_outer_bound ? 1 : 0);
	const size_t second_dimension_count = second.array_dimension_count() +
		(second_unknown_outer_bound ? 1 : 0);
	if (first_dimension_count != second_dimension_count) {
		return false;
	}
	const size_t shared_dimensions = std::min(
		first_dimension_count, second_dimension_count);
	for (size_t index = 0; index < shared_dimensions; ++index) {
		const size_t first_dimension = first_unknown_outer_bound && index == 0
			? 0
			: first.array_dimensions()[index - (first_unknown_outer_bound ? 1 : 0)];
		const size_t second_dimension = second_unknown_outer_bound && index == 0
			? 0
			: second.array_dimensions()[index - (second_unknown_outer_bound ? 1 : 0)];
		// A declaration of an unknown bound is compatible with a later bound.
		if (first_dimension != 0 && second_dimension != 0 && first_dimension != second_dimension) {
			return false;
		}
	}

	return true;
}

inline void stampLexicalScopeOnDeclaration(ASTNode& node, ScopeId scope_id) {
	if (!scope_id) {
		return;
	}
	if (FunctionDeclarationNode* func = get_function_decl_node_mut(node)) {
		func->decl_node().set_lexical_scope_id(scope_id);
		return;
	}
	if (VariableDeclarationNode* var = get_variable_decl_node_mut(node)) {
		var->declaration().set_lexical_scope_id(scope_id);
		return;
	}
	if (StructDeclarationNode* struct_decl = node.get_if<StructDeclarationNode>()) {
		struct_decl->set_lexical_scope_id(scope_id);
		return;
	}
	if (EnumDeclarationNode* enum_decl = node.get_if<EnumDeclarationNode>()) {
		enum_decl->set_lexical_scope_id(scope_id);
		return;
	}
	if (TypedefDeclarationNode* typedef_decl = node.get_if<TypedefDeclarationNode>()) {
		typedef_decl->set_lexical_scope_id(scope_id);
		return;
	}
	if (TemplateClassDeclarationNode* class_template = node.get_if<TemplateClassDeclarationNode>()) {
		class_template->class_decl_node().set_lexical_scope_id(scope_id);
		return;
	}
	if (DeclarationNode* decl = node.get_if<DeclarationNode>()) {
		decl->set_lexical_scope_id(scope_id);
	}
}

} // namespace SymbolTableDetail

class SymbolTable {
	friend class FrontendContext;

public:
	SymbolTable() = default;
	~SymbolTable() noexcept;
	SymbolTable(const SymbolTable&) = delete;
	SymbolTable& operator=(const SymbolTable&) = delete;
	SymbolTable(SymbolTable&&) = delete;
	SymbolTable& operator=(SymbolTable&&) = delete;

	// Reset publication and diagnostic state without changing this table's address.
	void reset();

	void setDiagnosticEngine(DiagnosticEngine& diagnostics) {
		diagnostics_ = &diagnostics;
	}

	ScopeId currentScopeId() const {
		// Committed scope slots survive exit; rollback discards provisional slots.
		return ScopeId{static_cast<uint32_t>(current_scope_index_ + 1)};
	}

	ScopeId lastLookupScopeId() const {
		return last_lookup_scope_id_;
	}

	ScopeId lastDeclaringScopeId() const {
		return last_declaring_scope_id_;
	}

	std::size_t scopeCount() const {
		return scopes_.size();
	}

	// The frontend transaction coordinates these table-local journal marks with
	// namespace-registry publication. Tables use the same nested mark/log model
	// as the existing declaration and template publication transactions.
	size_t beginPublicationTransaction() {
		publication_transaction_marks_.push_back({publication_mutations_.size(), scopes_.size(), current_scope_index_, last_lookup_scope_id_,
			last_declaring_scope_id_});
		return publication_transaction_marks_.size();
	}

	void validatePublicationTransactionDepth(size_t depth) const {
		if (publication_transaction_marks_.empty() || publication_transaction_marks_.size() != depth) {
			throw InternalError("SymbolTable: transactions must close in nesting order");
		}
	}


	void commitPublicationTransaction(size_t depth) {
		validatePublicationTransactionDepth(depth);
		publication_transaction_marks_.pop_back();
		if (publication_transaction_marks_.empty()) {
			publication_mutations_.clear();
			previous_type_specifier_states_.clear();
		}
	}

	void rollbackPublicationTransaction(size_t depth) {
		validatePublicationTransactionDepth(depth);
		const PublicationCheckpoint checkpoint = publication_transaction_marks_.back();
		for (size_t index = publication_mutations_.size(); index > checkpoint.mutation_count; --index) {
			undoPublicationMutation(publication_mutations_[index - 1U]);
		}
		publication_mutations_.resize(checkpoint.mutation_count);
		// Symbol undo entries can refer to provisional scopes. Reclaim those
		// slots only after every entry has been restored.
		while (scopes_.size() > checkpoint.scope_count) scopes_.pop_back();
		while (scope_metadata_.size() > checkpoint.scope_count) scope_metadata_.pop_back();
		current_scope_index_ = checkpoint.current_scope_index;
		last_lookup_scope_id_ = checkpoint.last_lookup_scope;
		last_declaring_scope_id_ = checkpoint.last_declaring_scope;
		publication_transaction_marks_.pop_back();
		if (publication_transaction_marks_.empty()) {
			publication_mutations_.clear();
			previous_type_specifier_states_.clear();
		}
	}

	void enablePersistentScopePublication();

	bool persistentScopePublicationEnabled() const {
		return publish_persistent_scopes_;
	}

	FrontendContext* persistentScopePublicationContext() const;

	std::size_t activeScopeDepth() const {
		return scopeMetadataAtIndex(current_scope_index_).depth;
	}

	// Lookup by translation-unit-local ScopeId. Zero and out-of-range IDs are
	// absent; in-range IDs do not carry context or generation provenance.
	// Persistent scopes assign ScopeId as index + 1, so this is O(1).
	const Scope* findScopeById(ScopeId scope_id) const {
		if (!scope_id || scope_id.value > scopes_.size()) {
			return nullptr;
		}
		return &scopes_[scope_id.value - 1];
	}

	// Lookup for ScopeIds produced by this SymbolTable (parent links, last-declaring
	// site, current scope). An out-of-range ID is an internal invariant
	// failure, not a recoverable publication rejection.
	const Scope& scopeById(ScopeId scope_id) const {
		if (!scope_id || scope_id.value > scopes_.size()) {
			throw InternalError("SymbolTable: ScopeId out of range");
		}
		return scopes_[scope_id.value - 1];
	}

	ScopeMetadataView legacyScopeMetadata(ScopeId scope_id) const {
		if (!scope_id || scope_id.value > scope_metadata_.size()) {
			throw InternalError("SymbolTable: ScopeId out of range");
		}
		return scope_metadata_[scope_id.value - 1];
	}

	bool insert([[maybe_unused]] const std::string& identifier, [[maybe_unused]] ASTNode node) {
		assert(false && "Use StringBuilder to pass a string_view to SymbolTable::insert, don't use std::string");
		return false;
	}

	bool insert(StringHandle identifierHandle, ASTNode node) {
		return insert(StringTable::getStringView(identifierHandle), node); // This should probably be the other way around
	}

	// Insert using QualifiedIdentifier.
	// Inserts under the unqualified name in the current scope.
	// Note: namespace_symbols_ insertion is handled by the existing insert(string_view)
	// pathway when the scope type is Namespace or Global.
	bool insert(QualifiedIdentifier qi, ASTNode node) {
		return insert(StringTable::getStringView(qi.identifier_handle), node);
	}

	bool insert(std::string_view identifier, ASTNode node) {
		last_declaring_scope_id_ = currentScopeId();
		SymbolTableDetail::stampLexicalScopeOnDeclaration(node, last_declaring_scope_id_);
		auto& current_scope = scopes_[current_scope_index_];
		const ScopeMetadataView current_metadata = scopeMetadataAtIndex(current_scope_index_);
		const bool ns_scope = current_metadata.scope_type == ScopeType::Namespace;
		const bool global_scope = current_metadata.scope_type == ScopeType::Global;

		// For namespace scopes, namespace_symbols_ is the source of truth for
		// redeclaration / overload detection across reopened blocks. Global and
		// other scopes still use the local symbols map.
		std::vector<ASTNode>* existing_ptr = nullptr;
		NamespaceHandle ns_handle{};
		StringHandle ns_key{};
		if (ns_scope) {
			ns_handle = get_current_namespace_handle();
			auto& ns_symbols = namespaceSymbolBucket(ns_handle);
			ns_key = StringTable::getOrInternStringHandle(identifier);
			auto ns_it = ns_symbols.find(ns_key);
			if (ns_it != ns_symbols.end()) {
				existing_ptr = &ns_it->second;
			}
		} else {
			auto it = current_scope.symbols.find(identifier);
			if (it != current_scope.symbols.end()) {
				existing_ptr = &it->second;
			}
		}

		// If this is a new identifier, create a new vector
		if (!existing_ptr) {
			if (ns_scope) {
				// Namespace scopes store members only in namespace_symbols_; do not
				// mirror into scope.symbols (namespace-scope using-declarations also
				// merge into namespace_symbols_; see materialize_using_declaration_symbols).
				recordNamespaceSymbolsMutation(ns_handle, ns_key);
				namespaceSymbolBucket(ns_handle)[ns_key] = std::vector<ASTNode>{node};
				return true;
			}
			std::string_view key = intern_string(identifier);
			recordScopeSymbolsMutation(current_scope_index_, key);
			current_scope.symbols[key] = std::vector<ASTNode>{node};
			if (global_scope) {
				ns_handle = get_current_namespace_handle();
				ns_key = StringTable::getOrInternStringHandle(identifier);
				/* Global scope keys existence off scope.symbols, so namespace_symbols_ can
				   in principle already hold entries this scope never saw. Append rather than
				   assign so such entries are never silently dropped. */
				auto& ns_symbols = namespaceSymbolBucket(ns_handle);
				auto ns_it = ns_symbols.find(ns_key);
				if (ns_it == ns_symbols.end()) {
					recordNamespaceSymbolsMutation(ns_handle, ns_key);
					ns_symbols[ns_key] = std::vector<ASTNode>{node};
				} else {
					recordNamespaceSymbolsMutation(ns_handle, ns_key);
					ns_it->second.push_back(node);
				}
			}
			return true;
		}

		// Identifier exists - check if we can add this as an overload
		auto& existing_nodes = *existing_ptr;

		// For non-function symbols (variables, etc.), don't allow duplicates in the same scope
		// This includes DeclarationNode and VariableDeclarationNode
		// Use helper function to check for both FunctionDeclarationNode and TemplateFunctionDeclarationNode
		if (!is_function_or_template_function(node)) {
			// Namespace-scope extern declarations and definitions share one entity.
			// The parser inserts a declaration before parsing its initializer, so the
			// final definition is merged by completeVariableDeclaration().
			if ((global_scope || ns_scope) &&
				node.is<VariableDeclarationNode>() &&
				!existing_nodes.empty() &&
				existing_nodes[0].is<VariableDeclarationNode>()) {
				const auto& new_variable = node.as<VariableDeclarationNode>();
				auto& existing_variable = existing_nodes[0].as<VariableDeclarationNode>();
				TypeSpecifierNode& existing_type =
					existing_variable.declaration().type_specifier_node();
				if (existing_variable.declaration().is_array() &&
					!existing_type.is_array() &&
					!existing_type.has_pointee_array_declarator()) {
					// Early insertion historically leaves object-array bounds in the
					// DeclarationNode only. Preserve that declaration as an unknown
					// bound until a redeclaration supplies a complete type.
					recordTypeSpecifierArrayNormalization(existing_type);
					existing_type.set_array(true, std::nullopt);
					existing_type.set_unsized_outer_array_dimension(true);
				}
				const bool compatible = SymbolTableDetail::variableTypesCompatible(
					new_variable.declaration().type_specifier_node(),
					existing_type);
				const bool storage_compatible =
					new_variable.is_thread_local() == existing_variable.is_thread_local() &&
					(new_variable.storage_class() == StorageClass::Extern ||
					 existing_variable.storage_class() == StorageClass::Extern) &&
					(existing_variable.storage_class() != StorageClass::Extern ||
					 new_variable.storage_class() == StorageClass::None ||
					 new_variable.storage_class() == StorageClass::Extern);
				if (compatible && storage_compatible) {
					return true;
				}
			}
			// Check if any existing symbol has a different type
			if (!existing_nodes.empty() && existing_nodes[0].type_name() != node.type_name()) {
				return false;
			}
			// Don't allow duplicate non-function symbols in the same scope
			return false;
		}

		// For function declarations (including template functions), allow overloading
		// Check if a function with the same signature already exists
		const FunctionDeclarationNode* new_func = get_function_decl_node(node);
		if (new_func) {
			const auto& new_params = new_func->parameter_nodes();

			// Check if a function with the same signature already exists
			for (size_t i = 0; i < existing_nodes.size(); ++i) {
				const FunctionDeclarationNode* existing_func = get_function_decl_node(existing_nodes[i]);
				if (existing_func) {
					const auto& existing_params = existing_func->parameter_nodes();

					// Check if parameter counts match
					if (new_params.size() == existing_params.size() &&
						new_func->is_variadic() == existing_func->is_variadic()) {
						// Check if all parameter types match
						bool all_match = true;
						for (size_t j = 0; j < new_params.size(); ++j) {
							const auto& new_param_type = new_params[j].as<DeclarationNode>().type_specifier_node();
							const auto& existing_param_type = existing_params[j].as<DeclarationNode>().type_specifier_node();

							if (!SymbolTableDetail::functionDeclaratorTypesCompatible(
								new_param_type, existing_param_type)) {
								all_match = false;
								break;
							}
						}

						// Also check return types for template specializations
						// (e.g., get<0> returns int, get<1> returns double - different specializations)
						if (all_match) {
							const auto& new_return_type = new_func->decl_node().type_specifier_node();
							const auto& existing_return_type = existing_func->decl_node().type_specifier_node();
							if (!SymbolTableDetail::functionDeclaratorTypesCompatible(
								new_return_type, existing_return_type)) {
								all_match = false;  // Different return types = different specializations
							}
						}

						if (all_match) {
							const bool new_is_template =
								node.is<TemplateFunctionDeclarationNode>();
							const bool existing_is_template =
								existing_nodes[i].is<TemplateFunctionDeclarationNode>();
							if (new_is_template != existing_is_template) {
								continue;
							}
							// Same signature found - replace forward declaration with definition if needed
							// If the new one has a definition and the existing one doesn't, replace it
							if (new_func->is_materialized() && !existing_func->is_materialized()) {
								if (ns_scope) {
									recordNamespaceSymbolReplacement(ns_handle, ns_key, i);
								} else {
									recordScopeSymbolReplacement(current_scope_index_, identifier, i);
								}
								existing_nodes[i] = node;

								if (global_scope) {
									// Global still uses scope.symbols as primary; mirror into namespace_symbols_
									NamespaceHandle mirror_ns = get_current_namespace_handle();
									auto& ns_symbols = namespaceSymbolBucket(mirror_ns);
									StringHandle key = StringTable::getOrInternStringHandle(identifier);

									auto ns_it = ns_symbols.find(key);
									if (ns_it != ns_symbols.end()) {
										for (size_t k = 0; k < ns_it->second.size(); ++k) {
											const FunctionDeclarationNode* ns_func = get_function_decl_node(ns_it->second[k]);
											if (ns_func) {
												const auto& ns_params = ns_func->parameter_nodes();

												if (ns_params.size() == new_params.size() &&
													ns_func->is_variadic() == new_func->is_variadic()) {
													bool params_match = true;
													for (size_t m = 0; m < ns_params.size(); ++m) {
														const auto& ns_param_type = ns_params[m].as<DeclarationNode>().type_specifier_node();
														const auto& new_param_type = new_params[m].as<DeclarationNode>().type_specifier_node();
														if (!SymbolTableDetail::functionDeclaratorTypesCompatible(
															ns_param_type, new_param_type)) {
															params_match = false;
															break;
														}
													}
													if (params_match) {
														recordNamespaceSymbolReplacement(mirror_ns, key, k);
														ns_it->second[k] = node;
														break;
													}
												}
											}
										}
									}
								}
								// Namespace scopes: existing_nodes already aliases namespace_symbols_
							}
							// Otherwise, it's a duplicate declaration - just ignore it
							return true;
						}
					}
				}
			}
		}

		// No matching signature found - add as new overload
		if (ns_scope) {
			recordNamespaceSymbolsMutation(ns_handle, ns_key);
		} else {
			recordScopeSymbolsMutation(current_scope_index_, identifier);
		}
		existing_nodes.push_back(node);

		if (ns_scope) {
			// existing_nodes already aliases namespace_symbols_; nothing else to update.
			return true;
		}

		// Global scope: also add to the persistent namespace map
		if (global_scope) {
			NamespaceHandle mirror_ns = get_current_namespace_handle();
			auto& ns_symbols = namespaceSymbolBucket(mirror_ns);
			StringHandle key = StringTable::getOrInternStringHandle(identifier);

			auto ns_it = ns_symbols.find(key);
			if (ns_it == ns_symbols.end()) {
				recordNamespaceSymbolsMutation(mirror_ns, key);
				ns_symbols[key] = std::vector<ASTNode>{node};
			} else {
				recordNamespaceSymbolsMutation(mirror_ns, key);
				ns_it->second.push_back(node);
			}
		}

		return true;
	}

	// Complete a namespace-scope variable after its initializer has been parsed.
	// The initial insert occurs before parsing the initializer to preserve the
	// point-of-declaration lookup rule.
	bool inheritVariableArrayBound(std::string_view identifier, ASTNode node) {
		const ScopeMetadataView metadata = scopeMetadataAtIndex(current_scope_index_);
		if (metadata.scope_type != ScopeType::Global && metadata.scope_type != ScopeType::Namespace) {
			return true;
		}
		if (!node.is<VariableDeclarationNode>()) {
			return false;
		}

		std::vector<ASTNode>* existing_ptr = nullptr;
		if (metadata.scope_type == ScopeType::Namespace) {
			const NamespaceHandle namespace_handle = get_current_namespace_handle();
			const StringHandle key = StringTable::getOrInternStringHandle(identifier);
			auto namespace_it = namespace_symbols_.find(namespace_handle);
			if (namespace_it != namespace_symbols_.end()) {
				auto symbol_it = namespace_it->second.find(key);
				if (symbol_it != namespace_it->second.end()) {
					existing_ptr = &symbol_it->second;
				}
			}
		} else {
			auto symbol_it = scopes_[current_scope_index_].symbols.find(identifier);
			if (symbol_it != scopes_[current_scope_index_].symbols.end()) {
				existing_ptr = &symbol_it->second;
			}
		}
		if (existing_ptr == nullptr || existing_ptr->empty() ||
			!existing_ptr->front().is<VariableDeclarationNode>()) {
			return true;
		}

		DeclarationNode& new_declaration = node.as<VariableDeclarationNode>().declaration();
		TypeSpecifierNode& new_type = new_declaration.type_specifier_node();
		const TypeSpecifierNode& existing_type =
			existing_ptr->front().as<VariableDeclarationNode>().declaration().type_specifier_node();
		if (!new_declaration.is_unsized_array() ||
			!new_type.has_unsized_outer_array_dimension() ||
			!existing_type.is_array() ||
			existing_type.has_unsized_outer_array_dimension()) {
			return true;
		}
		if (!SymbolTableDetail::variableTypesCompatible(new_type, existing_type)) {
			return false;
		}

		// The prior declaration supplies the omitted outer bound.  Marking the
		// declarator complete prevents initializer inference from replacing it.
		new_type.set_array_dimensions(existing_type.array_dimensions());
		new_type.set_unsized_outer_array_dimension(false);
		const DeclarationNode& existing_declaration =
			existing_ptr->front().as<VariableDeclarationNode>().declaration();
		new_declaration.set_array_dimensions(
			std::vector<ASTNode>(
				existing_declaration.array_dimensions().begin(),
				existing_declaration.array_dimensions().end()));
		new_declaration.set_unsized_array(false);
		return true;
	}

	bool completeVariableDeclaration(std::string_view identifier, ASTNode node) {
		const ScopeMetadataView metadata = scopeMetadataAtIndex(current_scope_index_);
		if (metadata.scope_type != ScopeType::Global && metadata.scope_type != ScopeType::Namespace) {
			return true;
		}

		std::vector<ASTNode>* existing_ptr = nullptr;
		NamespaceHandle namespace_handle{};
		StringHandle key{};
		if (metadata.scope_type == ScopeType::Namespace) {
			namespace_handle = get_current_namespace_handle();
			key = StringTable::getOrInternStringHandle(identifier);
			auto namespace_it = namespace_symbols_.find(namespace_handle);
			if (namespace_it != namespace_symbols_.end()) {
				auto symbol_it = namespace_it->second.find(key);
				if (symbol_it != namespace_it->second.end()) {
					existing_ptr = &symbol_it->second;
				}
			}
		} else {
			auto symbol_it = scopes_[current_scope_index_].symbols.find(identifier);
			if (symbol_it != scopes_[current_scope_index_].symbols.end()) {
				existing_ptr = &symbol_it->second;
			}
		}
		if (existing_ptr == nullptr || existing_ptr->empty() || !node.is<VariableDeclarationNode>() ||
			!existing_ptr->front().is<VariableDeclarationNode>()) {
			return false;
		}

		const auto& new_variable = node.as<VariableDeclarationNode>();
		const auto& existing_variable = existing_ptr->front().as<VariableDeclarationNode>();
		if (existing_ptr->front().raw_pointer() == node.raw_pointer()) {
			return true;
		}
		if (new_variable.is_thread_local() != existing_variable.is_thread_local() ||
			(existing_variable.storage_class() == StorageClass::Extern &&
			 new_variable.storage_class() != StorageClass::None &&
			 new_variable.storage_class() != StorageClass::Extern)) {
			return false;
		}
		if (!SymbolTableDetail::variableTypesCompatible(
				new_variable.declaration().type_specifier_node(),
				existing_variable.declaration().type_specifier_node())) {
			return false;
		}

		const bool new_is_definition =
			new_variable.storage_class() != StorageClass::Extern ||
			new_variable.initializer().has_value();
		const bool existing_is_definition =
			existing_variable.storage_class() != StorageClass::Extern ||
			existing_variable.initializer().has_value();
		if (new_is_definition && existing_is_definition) {
			return false;
		}
		const bool existing_has_unknown_outer_bound =
			existing_variable.declaration().type_specifier_node().has_unsized_outer_array_dimension();
		const bool new_has_known_outer_bound =
			!new_variable.declaration().type_specifier_node().has_unsized_outer_array_dimension();
		if ((new_is_definition && !existing_is_definition) ||
			(!new_is_definition && !existing_is_definition &&
				existing_has_unknown_outer_bound && new_has_known_outer_bound)) {
			const void* existing_raw_pointer = existing_ptr->front().raw_pointer();
			if (metadata.scope_type == ScopeType::Namespace) {
				recordNamespaceSymbolReplacement(namespace_handle, key, 0);
			} else {
				recordScopeSymbolReplacement(current_scope_index_, identifier, 0);
			}
			existing_ptr->front() = node;
			if (metadata.scope_type == ScopeType::Global) {
				const NamespaceHandle mirror_namespace = get_current_namespace_handle();
				const StringHandle mirror_key = StringTable::getOrInternStringHandle(identifier);
				auto& mirrored_symbols = namespaceSymbolBucket(mirror_namespace);
				auto mirrored_it = mirrored_symbols.find(mirror_key);
				if (mirrored_it != mirrored_symbols.end()) {
					for (std::size_t index = 0; index < mirrored_it->second.size(); ++index) {
						ASTNode& mirrored_node = mirrored_it->second[index];
						if (mirrored_node.raw_pointer() == existing_raw_pointer) {
							recordNamespaceSymbolReplacement(mirror_namespace, mirror_key, index);
							mirrored_node = node;
							break;
						}
					}
				}
			}
		}
		return true;
	}

	// Replace a non-function symbol in the current scope with a new node.
	// Used to implement C++20 [basic.scope.pdecl]: a variable's name is visible in its own
	// initializer, so a stub is pre-inserted before parsing the initializer and then replaced
	// with the fully-initialised VariableDeclarationNode once parsing completes.
	bool replace_variable(std::string_view identifier, ASTNode new_node) {
		SymbolTableDetail::stampLexicalScopeOnDeclaration(
			new_node, currentScopeId());
		auto& current_scope = scopes_[current_scope_index_];
		if (scopeMetadataAtIndex(current_scope_index_).scope_type == ScopeType::Namespace) {
			NamespaceHandle ns_handle = get_current_namespace_handle();
			StringHandle key = StringTable::getOrInternStringHandle(identifier);
			auto ns_map_it = namespace_symbols_.find(ns_handle);
			if (ns_map_it == namespace_symbols_.end()) {
				return false;
			}
			auto it = ns_map_it->second.find(key);
			if (it == ns_map_it->second.end() || it->second.empty()) {
				return false;
			}
			if (is_function_or_template_function(it->second[0])) {
				return false;
			}
			recordNamespaceSymbolReplacement(ns_handle, key, 0);
			it->second[0] = new_node;
			return true;
		}
		auto it = current_scope.symbols.find(identifier);
		if (it == current_scope.symbols.end() || it->second.empty()) {
			return false;
		}
		if (is_function_or_template_function(it->second[0])) {
			return false;
		}
		recordScopeSymbolReplacement(current_scope_index_, identifier, 0);
		it->second[0] = new_node;
		return true;
	}

	// Insert a symbol into the global scope (scope_level 0) regardless of current scope
	// This is useful for variable template instantiations that happen during function parsing
	bool insertGlobal(std::string_view identifier, ASTNode node) {
		if (scopes_.empty()) {
			return false;  // No global scope exists
		}

		auto& global_scope = scopes_[0];	 // Global scope is always at index 0
		last_declaring_scope_id_ = ScopeId{1};
		SymbolTableDetail::stampLexicalScopeOnDeclaration(node, ScopeId{1});
		// First, try to find the identifier without interning
		auto it = global_scope.symbols.find(identifier);

		// If this is a new identifier, intern it and create a new vector
		if (it == global_scope.symbols.end()) {
			std::string_view key = intern_string(identifier);
			recordScopeSymbolsMutation(0, key);
			global_scope.symbols[key] = std::vector<ASTNode>{node};
			return true;
		}

		// Identifier exists - for global variables, don't allow duplicates
		// (We could enhance this to handle overloading if needed)
		return false;
	}

	ScopeType get_current_scope_type() const {
		return scopeMetadataAtIndex(current_scope_index_).scope_type;
	}

	std::optional<ScopeType> get_scope_type(ScopeHandle handle) const {
		for (std::size_t scope_index = current_scope_index_; scope_index < scopes_.size();) {
			const ScopeMetadataView metadata = scopeMetadataAtIndex(scope_index);
			if (metadata.depth == handle.scope_level) {
				return metadata.scope_type;
			}
			if (!metadata.parent_id) {
				break;
			}
			scope_index = metadata.parent_id.value - 1;
		}
		return std::nullopt;
	}

	ScopeHandle get_current_scope_handle() const {
		return ScopeHandle{.scope_level = scopeMetadataAtIndex(current_scope_index_).depth};
	}

	bool contains(std::string_view identifier) const {
		return lookup(identifier).has_value();
	}

	bool contains(StringHandle identifierHandle) const {
		return lookup(StringTable::getStringView(identifierHandle)).has_value();
	}

	std::optional<ASTNode> lookup(std::string_view identifier) const {
		return lookup(identifier, get_current_scope_handle());
	}

	std::optional<ASTNode> lookup(StringHandle identifierHandle) const {
		return lookup(StringTable::getStringView(identifierHandle), get_current_scope_handle());
	}

	std::optional<ASTNode> lookup_with_template_check(StringHandle identifier, std::function<bool(std::string_view)> is_template_param) const {
		return lookup_with_template_check(StringTable::getStringView(identifier), std::move(is_template_param));
	}
	// Lookup with template parameter checking callback
	std::optional<ASTNode> lookup_with_template_check(std::string_view identifier, std::function<bool(std::string_view)> is_template_param) const {
		// First check if it's a template parameter
		if (is_template_param(identifier)) {
			// Return a special marker - the caller should create a TemplateParameterReferenceNode
			return std::nullopt;	 // We'll handle this in the caller
		}

		// Otherwise, do normal lookup
		return lookup(identifier);
	}

	// Check if an identifier is a template parameter (called from Parser)
	bool is_template_parameter(std::string_view name) const;
	bool is_template_parameter(StringHandle name) const {
		return is_template_parameter(StringTable::getStringView(name));
	}

	std::optional<ASTNode> lookup(StringHandle identifier, ScopeHandle scope_limit_handle) const {
		return lookup(StringTable::getStringView(identifier), scope_limit_handle);
	}

	std::optional<ASTNode> lookup(std::string_view identifier, ScopeHandle scope_limit_handle) const {
		last_lookup_scope_id_ = currentScopeId();
		NamespaceHandle namespace_handle = get_current_namespace_handle();
		NamespaceHandle scope_namespace = namespace_handle;

		const uint32_t limit_depth = static_cast<uint32_t>(scope_limit_handle.scope_level);
		std::size_t scope_index = current_scope_index_;
		const ScopeMetadataView current_metadata = scopeMetadataAtIndex(current_scope_index_);
		const uint32_t scopes_to_skip = current_metadata.depth > limit_depth
			? current_metadata.depth - static_cast<uint32_t>(limit_depth)
			: 0;
		for (uint32_t skip = 0; skip < scopes_to_skip; ++skip) {
			const ScopeMetadataView metadata = scopeMetadataAtIndex(scope_index);
			if (!metadata.parent_id) {
				return std::nullopt;
			}
			scope_index = metadata.parent_id.value - 1;
		}

		while (scope_index < scopes_.size()) {
			const Scope& scope = scopes_[scope_index];
			const ScopeMetadataView metadata = scopeMetadataAtIndex(scope_index);

			// For namespace scopes, probe namespace_symbols_ before the local symbols map.
			// Members and namespace-scope using-declarations live in namespace_symbols_;
			// scope.symbols holds block/function-scope using-declarations only.
			// Advance scope_namespace exactly once per Namespace scope regardless of hit/miss.
			if (metadata.scope_type == ScopeType::Namespace) {
				if (!scope_namespace.isGlobal()) {
					StringHandle key = StringTable::getOrInternStringHandle(identifier);
					auto result = lookup_qualified_first(scope_namespace, key);
					if (result.has_value()) {
						return result;
					}
				}
				scope_namespace = gNamespaceRegistry.getParent(scope_namespace);
			}

			// Check direct symbols in this scope. Using declarations are materialized
			// here so they correctly participate in shadowing and overload formation.
			auto symbolIt = scope.symbols.find(identifier);
			if (symbolIt != scope.symbols.end() && !symbolIt->second.empty()) {
				// Return the first match for backward compatibility
				return symbolIt->second[0];
			}

			// Fall back to unresolved using declarations in this scope.
			auto using_handle_it = scope.using_declarations_handles.find(identifier);
			if (using_handle_it != scope.using_declarations_handles.end()) {
				const auto& [using_namespace_handle, original_name] = using_handle_it->second;
				auto result = lookup_qualified(using_namespace_handle, original_name);
				if (result.has_value()) {
					return result;
				}
			}

			// Check using directives in this scope
			auto using_result = lookup_using_directives_first(scope, identifier);
			if (using_result.has_value()) {
				return using_result;
			}

			if (!metadata.parent_id) {
				break;
			}
			scope_index = metadata.parent_id.value - 1;
		}

		return std::nullopt;
	}

	// Overload that accepts template parameters (eliminates global callback)
	std::optional<ASTNode> lookup(StringHandle identifier,
								  ScopeHandle scope_limit_handle,
								  const TemplateParamNameVector* template_params) const {
		// Check if this is a template parameter
		if (template_params) {
			auto it = std::find(template_params->begin(), template_params->end(), identifier);
			if (it != template_params->end()) {
				// This is a template parameter - create a TemplateParameterReferenceNode
				FLASH_LOG(Symbols, Debug, "SymbolTable lookup found template parameter '", identifier,
						  "' in provided template params, creating TemplateParameterReferenceNode");
				Token token(Token::Type::Identifier, StringTable::getStringView(identifier), 0, 0, 0);
				return ASTNode::emplace_node<TemplateParameterReferenceNode>(identifier, token);
			}
		}

		// Otherwise, use the regular lookup
		return lookup(identifier, scope_limit_handle);
	}

	// New method to get all overloads of a function
	std::vector<ASTNode> lookup_all(std::string_view identifier) const {
		return lookup_all(identifier, get_current_scope_handle());
	}

	std::vector<ASTNode> lookup_all(std::string_view identifier, ScopeHandle scope_limit_handle) const {
		last_lookup_scope_id_ = currentScopeId();
		NamespaceHandle namespace_handle = get_current_namespace_handle();
		NamespaceHandle scope_namespace = namespace_handle;

		const uint32_t limit_depth = static_cast<uint32_t>(scope_limit_handle.scope_level);
		std::size_t scope_index = current_scope_index_;
		const ScopeMetadataView current_metadata = scopeMetadataAtIndex(current_scope_index_);
		const uint32_t scopes_to_skip = current_metadata.depth > limit_depth
			? current_metadata.depth - static_cast<uint32_t>(limit_depth)
			: 0;
		for (uint32_t skip = 0; skip < scopes_to_skip; ++skip) {
			const ScopeMetadataView metadata = scopeMetadataAtIndex(scope_index);
			if (!metadata.parent_id) {
				return {};
			}
			scope_index = metadata.parent_id.value - 1;
		}

		while (scope_index < scopes_.size()) {
			const Scope& scope = scopes_[scope_index];
			const ScopeMetadataView metadata = scopeMetadataAtIndex(scope_index);

			// For namespace scopes, probe namespace_symbols_ before the local symbols map.
			// Members and namespace-scope using-declarations live in namespace_symbols_;
			// scope.symbols holds block/function-scope using-declarations only.
			// Advance scope_namespace exactly once per Namespace scope regardless of hit/miss.
			if (metadata.scope_type == ScopeType::Namespace) {
				if (!scope_namespace.isGlobal()) {
					StringHandle key = StringTable::getOrInternStringHandle(identifier);
					auto namespace_results = lookup_qualified_all(scope_namespace, key);
					if (!namespace_results.empty()) {
						return namespace_results;
					}
				}
				scope_namespace = gNamespaceRegistry.getParent(scope_namespace);
			}

			// Check direct symbols in this scope. Using declarations are materialized
			// into this map so ordinary lookup sees the full reachable overload set.
			auto symbolIt = scope.symbols.find(identifier);
			if (symbolIt != scope.symbols.end()) {
				return symbolIt->second;
			}

			// Fall back to unresolved using declarations in this scope.
			auto using_handle_it = scope.using_declarations_handles.find(identifier);
			if (using_handle_it != scope.using_declarations_handles.end()) {
				const auto& [using_namespace_handle, original_name] = using_handle_it->second;
				auto result = lookup_qualified_all(using_namespace_handle, original_name);
				if (!result.empty()) {
					return result;
				}
			}

			// Check using directives in this scope
			auto using_result = lookup_all_using_directives_first(scope, identifier);
			if (!using_result.empty()) {
				return using_result;
			}

			if (!metadata.parent_id) {
				break;
			}
			scope_index = metadata.parent_id.value - 1;
		}

		return {};
	}

	// Lookup all overloads in a specific namespace
	// A selected callback already has a declaration owner. Do not collect
	// overloads from using-directives or inline child namespaces again.
	std::optional<ASTNode> findNamespaceFunction(NamespaceHandle owner, StringHandle name, EntityId target) const {
		const auto ns = namespace_symbols_.find(owner);
		if (!target || ns == namespace_symbols_.end()) {
			return std::nullopt;
		}
		const auto symbols = ns->second.find(name);
		if (symbols != ns->second.end()) {
			for (const ASTNode& symbol : symbols->second) {
				const auto* function = symbol.get_if<FunctionDeclarationNode>();
				if (function != nullptr && function->entity_id() == target) {
					return symbol;
				}
			}
		}
		return std::nullopt;
	}

	std::vector<ASTNode> lookup_qualified_all(NamespaceHandle namespace_handle, std::string_view identifier) const {
		StringHandle key = StringTable::getOrInternStringHandle(identifier);
		return lookup_qualified_all(namespace_handle, key);
	}

	std::vector<ASTNode> lookup_qualified_all(NamespaceHandle namespace_handle, StringHandle identifier) const {
		if (!namespace_handle.isValid()) {
			return {};
		}
		std::vector<ASTNode> result;
		gNamespaceRegistry.forEachInlineChildNamespace(namespace_handle, [&](NamespaceHandle visible_ns) {
			auto ns_it = namespace_symbols_.find(visible_ns);
			if (ns_it == namespace_symbols_.end()) {
				return;
			}
			auto symbol_it = ns_it->second.find(identifier);
			if (symbol_it == ns_it->second.end() || symbol_it->second.empty()) {
				return;
			}
			if (result.empty()) {
				result = symbol_it->second;
				return;
			}
			if (!is_pure_function_set(result) || !is_pure_function_set(symbol_it->second)) {
				// C++20 [namespace.qual]: if the same name is found in two
				// different namespaces of the inline namespace set and the
				// declarations do not denote the same entity and are not both
				// function/function-template sets, the result is ill-formed.
				throwAmbiguousQualifiedLookup(identifier);
			}
			append_unique_function_overloads(result, symbol_it->second);
		});
		return result;
	}

	template <typename StringContainer>
	std::vector<ASTNode> lookup_qualified_all(const StringContainer& namespaces, std::string_view identifier) const {
		return lookup_qualified_all(resolve_namespace_handle_impl(namespaces), identifier);
	}

	// Result of an unqualified lookup whose lexical context is a declaration
	// namespace rather than the current scope stack. The namespace identifies
	// the scope that declared the found entity (for qualified-name recovery).
	struct NamespaceChainLookupResult {
		ASTNode symbol;
		NamespaceHandle namespace_handle;
	};

	// A namespace-scope using-declaration stores the imported name in
	// namespace_symbols_, so the found namespace is the importer, not the
	// declaration's namespace. Recover the nominated namespace from the
	// persistent namespace scope's using-declaration map.
	std::optional<NamespaceHandle> find_using_declaration_origin(NamespaceHandle namespace_handle, StringHandle identifier) const {
		const NamespaceHandle target = namespace_handle.isGlobal() ? NamespaceRegistry::GLOBAL_NAMESPACE : namespace_handle;
		for (std::size_t index = 0; index < scopes_.size(); ++index) {
			const ScopeMetadataView metadata = scopeMetadataAtIndex(index);
			if (metadata.scope_type != ScopeType::Namespace && metadata.scope_type != ScopeType::Global) {
				continue;
			}
			const NamespaceHandle scope_namespace = metadata.namespace_handle.isValid()
				? metadata.namespace_handle
				: NamespaceRegistry::GLOBAL_NAMESPACE;
			if (scope_namespace != target) {
				continue;
			}
			const auto& handles = scopes_[index].using_declarations_handles;
			const auto it = handles.find(StringTable::getStringView(identifier));
			if (it != handles.end()) {
				return it->second.first;
			}
		}
		return std::nullopt;
	}

	// C++20 [basic.lookup.unqual] restricted to a known declaration namespace:
	// the namespace itself, each enclosing namespace, then the global scope.
	// Used when evaluating or instantiating code outside its original lexical
	// scope. Inline namespace transparency comes from lookup_qualified.
	std::optional<NamespaceChainLookupResult> lookup_in_namespace_chain(NamespaceHandle start, StringHandle identifier) const {
		for (NamespaceHandle current = start; current.isValid(); current = gNamespaceRegistry.getParent(current)) {
			if (auto symbol = lookup_qualified(current, identifier); symbol.has_value()) {
				NamespaceHandle declaration_namespace = current;
				for (uint32_t depth = 0; depth < 32; ++depth) {
					const std::optional<NamespaceHandle> origin = find_using_declaration_origin(declaration_namespace, identifier);
					if (!origin.has_value() || *origin == declaration_namespace) {
						break;
					}
					declaration_namespace = *origin;
				}
				return NamespaceChainLookupResult{std::move(*symbol), declaration_namespace};
			}
			if (current.isGlobal()) {
				break;
			}
		}
		return std::nullopt;
	}

	std::optional<NamespaceChainLookupResult> lookup_in_namespace_chain(NamespaceHandle start, std::string_view identifier) const {
		return lookup_in_namespace_chain(start, StringTable::getOrInternStringHandle(identifier));
	}

	// Overload-set variant for call and type lookup, merging declarations from
	// the first namespace in the chain that declares the name.
	std::vector<ASTNode> lookup_all_in_namespace_chain(NamespaceHandle start, StringHandle identifier) const {
		for (NamespaceHandle current = start; current.isValid(); current = gNamespaceRegistry.getParent(current)) {
			std::vector<ASTNode> symbols = lookup_qualified_all(current, identifier);
			if (!symbols.empty() || current.isGlobal()) {
				return symbols;
			}
		}
		return {};
	}

	std::vector<ASTNode> lookup_all_in_namespace_chain(NamespaceHandle start, std::string_view identifier) const {
		return lookup_all_in_namespace_chain(start, StringTable::getOrInternStringHandle(identifier));
	}

	// Returns true if name exists in adl_only_symbols_ (across any namespace).
	// Used to emit a proper compile error when a hidden friend is called without
	// an argument that triggers ADL (C++20 [basic.lookup.argdep]).
	// O(1) thanks to the dedicated adl_only_function_names_ set.
	bool is_adl_only_function_name(std::string_view name) const {
		StringHandle key = StringTable::getOrInternStringHandle(name);
		return adl_only_function_names_.find(key) != adl_only_function_names_.end();
	}

	// Register a symbol directly into a namespace's persistent symbol table.
	// Used for hidden friend functions defined inside class bodies so that
	// lookup_adl() can find them even though the current scope is the struct scope.
	// When adl_only is true the symbol is stored in adl_only_symbols_ instead of
	// namespace_symbols_, making it invisible to ordinary unqualified lookup while
	// still reachable via lookup_adl() (C++20 [basic.lookup.argdep]).
	// When adl_only is false, the symbol is stored in namespace_symbols_
	// and is visible to both ordinary unqualified lookup and ADL.
	void insert_into_namespace(NamespaceHandle ns, StringHandle name_handle, ASTNode node, bool adl_only) {
		if (!ns.isValid())
			return;
		auto& target = adl_only ? adlOnlySymbolBucket(ns) : namespaceSymbolBucket(ns);
		auto it = target.find(name_handle);
		if (adl_only) {
			recordAdlOnlySymbolsMutation(ns, name_handle);
		} else {
			recordNamespaceSymbolsMutation(ns, name_handle);
		}
		if (it == target.end()) {
			target[name_handle] = std::vector<ASTNode>{node};
		} else {
			it->second.push_back(node);
		}
		if (adl_only && adl_only_function_names_.find(name_handle) == adl_only_function_names_.end()) {
			PublicationMutation mutation;
			mutation.kind = PublicationMutationKind::AdlOnlyNameInsertion;
			mutation.namespace_key = name_handle;
			recordPublicationMutation(std::move(mutation));
			adl_only_function_names_.insert(name_handle);
		}
	}

	// Search only adl_only_symbols_ (hidden friends) for the given function name
	// in associated namespaces of the argument types.  Unlike lookup_adl(), this
	// does NOT search namespace_symbols_, so it is safe to call when the caller
	// has already collected namespace_symbols_ candidates via lookup_all().
	// This avoids duplicate candidates that would cause false ambiguity.
	std::vector<ASTNode> lookup_adl_only(std::string_view func_name,
										 std::span<const TypeSpecifierNode> arg_types) const {
		std::vector<ASTNode> result;
		std::unordered_set<NamespaceHandle> visited;
		StringHandle key = StringTable::getOrInternStringHandle(func_name);

		auto collect_from_ns = [&](NamespaceHandle ns) {
			if (!ns.isValid() || visited.count(ns))
				return;
			// Expand ns to include inline-linked relatives per C++20 [basic.lookup.argdep]/2.
			gNamespaceRegistry.forEachInlineLinkedNamespace(ns, [&](NamespaceHandle related) {
				if (!visited.insert(related).second)
					return;
				auto adl_it = adl_only_symbols_.find(related);
				if (adl_it == adl_only_symbols_.end())
					return;
				auto sym_it = adl_it->second.find(key);
				if (sym_it == adl_it->second.end())
					return;
				result.insert(result.end(), sym_it->second.begin(), sym_it->second.end());
			});
		};

		std::unordered_set<size_t> visited_types;
		for (const auto& arg_type : arg_types) {
			TypeIndex ti = arg_type.type_index();
			const TypeInfo* type_info = tryGetTypeInfo(ti);
			if (!type_info)
				continue;
			if (const StructTypeInfo* si = type_info->getStructInfo()) {
				visited_types.insert(ti.index());
				collect_struct_associated_namespaces(si, collect_from_ns, visited_types);
			} else if (type_info->getEnumInfo()) {
				// C++20 [basic.lookup.argdep]/2: the associated namespace of an
				// enumeration type is its innermost enclosing namespace.
				// Use TypeInfo::namespace_handle_ which is set by add_enum_type().
				collect_from_ns(type_info->namespaceHandle());
			}
		}
		return result;
	}

	// Returns the set of namespace handles that are eligible for operator template lookup.
	// Includes:
	//   1. The global namespace (always eligible via ordinary unqualified lookup).
	//   2. Namespaces present in the current scope chain (ordinary unqualified lookup).
	//   3. Using-directive targets reachable from the current scope chain.
	//   4. Associated namespaces of each argument type (ADL, C++20 [basic.lookup.argdep]/2).
	// Non-inline nested namespaces of an associated namespace are intentionally excluded:
	// e.g. std::rel_ops is not associated with std::pair, so operator templates defined
	// there must not be found when the operands are of type pair<X,Y>.
	std::unordered_set<NamespaceHandle> get_adl_eligible_namespaces(
		std::span<const TypeSpecifierNode> arg_types) const {
		std::unordered_set<NamespaceHandle> result;
		// 1. Global namespace is always eligible.
		result.insert(NamespaceRegistry::GLOBAL_NAMESPACE);
		// 2 & 3. Active scope chain: each namespace frame and its using directives.
		for (std::size_t scope_index = current_scope_index_; scope_index < scopes_.size();) {
			const Scope& scope = scopes_[scope_index];
			const ScopeMetadataView metadata = scopeMetadataAtIndex(scope_index);
			if (metadata.namespace_handle.isValid()) {
				result.insert(metadata.namespace_handle);
			}
			for (const auto& using_ns : scope.using_directive_paths) {
				if (using_ns.isValid()) {
					result.insert(using_ns);
				}
			}
			if (!metadata.parent_id) {
				break;
			}
			scope_index = metadata.parent_id.value - 1;
		}
		// 4. Associated namespaces of argument types, expanded for inline namespace transparency.
		// Per C++20 [basic.lookup.argdep]/2: if an associated namespace is an inline namespace
		// its enclosing namespace is also included (parent transparency), and if an associated
		// namespace has inline namespaces those are also included (child transparency).
		std::unordered_set<size_t> visited_types;
		auto add_ns = [&](NamespaceHandle ns) {
			if (!ns.isValid() || result.count(ns))
				return;
			gNamespaceRegistry.forEachInlineLinkedNamespace(ns, [&](NamespaceHandle related) {
				result.insert(related);
			});
		};
		for (const auto& arg_type : arg_types) {
			TypeIndex ti = arg_type.type_index();
			if (const TypeInfo* type_info = tryGetTypeInfo(ti)) {
				if (const StructTypeInfo* si = type_info->getStructInfo()) {
					if (!visited_types.insert(ti.index()).second) continue;
					collect_struct_associated_namespaces(si, add_ns, visited_types);
				} else if (type_info->getEnumInfo()) {
					add_ns(type_info->namespaceHandle());
				}
			}
		}
		return result;
	}

	// Collect ADL candidates per C++20 [basic.lookup.argdep].
	// For each argument type that is a struct/class, searches the namespace in which
	// the struct was declared, plus namespaces of all its base classes (recursively).
	// Suppressed when ordinary lookup already found a blocking non-function declaration.
	// Also searches adl_only_symbols_ so that hidden friends defined inside class bodies
	// are reachable via ADL but not via ordinary unqualified lookup.
	std::vector<ASTNode> lookup_adl(std::string_view func_name,
									std::span<const TypeSpecifierNode> arg_types) const {
		std::vector<ASTNode> result;
		std::unordered_set<NamespaceHandle> visited;
		// Intern once; reused by both lookup_qualified_all and the adl_only_symbols_ search.
		StringHandle key = StringTable::getOrInternStringHandle(func_name);

		auto search_ns = [&](NamespaceHandle ns) {
			if (!ns.isValid() || visited.count(ns))
				return;
			// Expand ns to include inline-linked relatives per C++20 [basic.lookup.argdep]/2.
			// Search each related namespace directly (not via lookup_qualified_all) to avoid
			// double-expansion: forEachInlineLinkedNamespace already visits all inline relatives,
			// so calling lookup_qualified_all here would re-visit their inline children and
			// produce duplicate candidates.
			gNamespaceRegistry.forEachInlineLinkedNamespace(ns, [&](NamespaceHandle related) {
				if (!visited.insert(related).second)
					return;
				// Search regular namespace symbols — direct lookup, no child expansion.
				auto ns_it = namespace_symbols_.find(related);
				if (ns_it != namespace_symbols_.end()) {
					auto sym_it = ns_it->second.find(key);
					if (sym_it != ns_it->second.end()) {
						result.insert(result.end(), sym_it->second.begin(), sym_it->second.end());
					}
				}
				// Also search ADL-only (hidden friend) symbols
				auto adl_it = adl_only_symbols_.find(related);
				if (adl_it != adl_only_symbols_.end()) {
					auto sym_it = adl_it->second.find(key);
					if (sym_it != adl_it->second.end()) {
						result.insert(result.end(), sym_it->second.begin(), sym_it->second.end());
					}
				}
			});
		};

		std::unordered_set<size_t> visited_types;
		for (const auto& arg_type : arg_types) {
			TypeIndex ti = arg_type.type_index();
			if (const TypeInfo* type_info = tryGetTypeInfo(ti)) {
				if (const StructTypeInfo* si = type_info->getStructInfo()) {
					visited_types.insert(ti.index());
					collect_struct_associated_namespaces(si, search_ns, visited_types);
				} else if (type_info->getEnumInfo()) {
					// C++20 [basic.lookup.argdep]/2: the associated namespace of an
					// enumeration type is its innermost enclosing namespace.
					// Use TypeInfo::namespace_handle_ which is set by add_enum_type().
					search_ns(type_info->namespaceHandle());
				}
			}
		}
		return result;
	}

	// Resolve function overload based on argument types (full type info)
	// Returns the best matching function declaration, or nullopt if no match or ambiguous
	std::optional<ASTNode> lookup_function(std::string_view identifier, std::span<const TypeSpecifierNode> arg_types) const {
		return lookup_function(identifier, arg_types, get_current_scope_handle());
	}

	// Helper: Check if a parameter's full type matches an expected TypeSpecifierNode
	// Compares base type, type_index (for struct types), pointer depth, and reference qualifier
	static bool parameterMatchesType(const ASTNode& param, const TypeSpecifierNode& expected) {
		if (!param.is<DeclarationNode>())
			return false;
		const auto& type_node = param.as<DeclarationNode>().type_node();
		if (!type_node.is<TypeSpecifierNode>())
			return false;
		const auto& actual = type_node.as<TypeSpecifierNode>();
		// Base type must match
		if (actual.type() != expected.type())
			return false;
		// For struct types, type_index must also match
		if (actual.category() == TypeCategory::Struct && actual.type_index() != expected.type_index())
			return false;
		// Pointer depth must match (e.g. int vs int* vs int**)
		if (actual.runtime_pointer_depth() != expected.runtime_pointer_depth())
			return false;
		// Reference qualifier must match (e.g. int& vs int&& vs int)
		if (actual.reference_qualifier() != expected.reference_qualifier())
			return false;
		return true;
	}

	std::optional<ASTNode> lookup_function(std::string_view identifier, std::span<const TypeSpecifierNode> arg_types, ScopeHandle scope_limit_handle) const {
		// Get all overloads
		auto overloads = lookup_all(identifier, scope_limit_handle);
		if (overloads.empty()) {
			return std::nullopt;
		}

		// If only one overload, return it
		if (overloads.size() == 1) {
			return overloads[0];
		}

		// Multiple overloads - find the best match based on argument types
		// Try exact type match (accounting for default arguments)
		for (const auto& overload : overloads) {
			if (!overload.is<FunctionDeclarationNode>())
				continue;
			const auto& func_decl = overload.as<FunctionDeclarationNode>();
			const auto& params = func_decl.parameter_nodes();
			size_t min_required = countMinRequiredArgs(func_decl);
			if (arg_types.size() < min_required || arg_types.size() > params.size())
				continue;

			bool exact_match = true;
			for (size_t i = 0; i < arg_types.size(); ++i) {
				if (!parameterMatchesType(params[i], arg_types[i])) {
					exact_match = false;
					break;
				}
			}
			if (exact_match)
				return overload;
		}

		// Try parameter count match only (allows implicit conversions)
		// Also accounts for default arguments
		for (const auto& overload : overloads) {
			if (!overload.is<FunctionDeclarationNode>())
				continue;
			const auto& func_decl = overload.as<FunctionDeclarationNode>();
			const auto& params = func_decl.parameter_nodes();
			size_t min_required = countMinRequiredArgs(func_decl);
			if (arg_types.size() >= min_required && arg_types.size() <= params.size()) {
				return overload;
			}
		}

		// No viable overload found — return nullopt (ambiguous or no-match is ill-formed)
		return std::nullopt;
	}

	// Return the ScopeType of the scope that directly contains this identifier.
	// Searches scope.symbols (innermost first), then falls back to namespace_symbols_.
	// Returns nullopt if not found anywhere.
	std::optional<ScopeType> get_scope_type_of_symbol(std::string_view identifier) const {
		for (std::size_t scope_index = current_scope_index_; scope_index < scopes_.size();) {
			const Scope& scope = scopes_[scope_index];
			auto symbolIt = scope.symbols.find(identifier);
			if (symbolIt != scope.symbols.end() && !symbolIt->second.empty()) {
				return scopeMetadataAtIndex(scope_index).scope_type;
			}
			const ScopeMetadataView metadata = scopeMetadataAtIndex(scope_index);
			if (!metadata.parent_id) {
				break;
			}
			scope_index = metadata.parent_id.value - 1;
		}
		// Symbol may be in namespace_symbols_ (e.g. found via using-directive) but not
		// materialised into any scope's symbols map. Treat that as namespace-scope.
		StringHandle key = StringTable::getOrInternStringHandle(identifier);
		for (const auto& [ns_handle, symbols] : namespace_symbols_) {
			if (symbols.find(key) != symbols.end()) {
				return ScopeType::Namespace;
			}
		}
		return std::nullopt;
	}

	void enter_scope(ScopeType scopeType) {
		validateScopeEntryIfEnabled();
		const ScopeMetadataView parent_metadata = scopeMetadataAtIndex(current_scope_index_);
		const uint32_t new_depth = parent_metadata.depth + 1;
		const ScopeId parent_id = currentScopeId();
		scopes_.emplace_back();
		appendScopeMetadata(
			ScopeMetadataView{
				parent_id,
				new_depth,
				scopeType,
				NamespaceHandle{NamespaceHandle::INVALID_HANDLE}});
		current_scope_index_ = scopes_.size() - 1;
		publishPersistentScopeEnterIfEnabled(parent_id, scopeType, new_depth, NamespaceHandle{NamespaceHandle::INVALID_HANDLE});
	}

	void enter_namespace(NamespaceHandle ns_handle) {
		validateScopeEntryIfEnabled();
		const ScopeMetadataView parent_metadata = scopeMetadataAtIndex(current_scope_index_);
		const uint32_t new_depth = parent_metadata.depth + 1;
		const ScopeId parent_id = currentScopeId();
		Scope scope;
		if (ns_handle.isValid() && !ns_handle.isGlobal()) {
			gNamespaceRegistry.markDeclared(ns_handle);
			const NamespaceEntry& entry = gNamespaceRegistry.getEntry(ns_handle);
			scope.namespace_name = entry.name;
			// Namespace members live in namespace_symbols_; lookup/lookup_all probe that
			// map for Namespace scopes, and insert() uses it as the source of truth for
			// redeclarations across reopened blocks. Do not preload into scope.symbols.
		}
		scopes_.push_back(std::move(scope));
		appendScopeMetadata(ScopeMetadataView{parent_id, new_depth, ScopeType::Namespace, ns_handle});
		current_scope_index_ = scopes_.size() - 1;
		publishPersistentScopeEnterIfEnabled(parent_id, ScopeType::Namespace, new_depth, ns_handle);
	}

	void enter_namespace(std::string_view namespace_name) {
		validateScopeEntryIfEnabled();
		NamespaceHandle parent_handle = get_current_namespace_handle();
		StringHandle name_handle = StringTable::getOrInternStringHandle(namespace_name);
		NamespaceHandle ns_handle = gNamespaceRegistry.getOrCreateNamespace(parent_handle, name_handle);
		if (!ns_handle.isValid()) {
			FLASH_LOG(Symbols, Error, "Namespace handle creation failed for '", namespace_name, "'");
			const ScopeMetadataView parent_metadata = scopeMetadataAtIndex(current_scope_index_);
			const uint32_t new_depth = parent_metadata.depth + 1;
			const ScopeId parent_id = currentScopeId();
			scopes_.emplace_back(Scope(name_handle));
			appendScopeMetadata(
				ScopeMetadataView{
					parent_id,
					new_depth,
					ScopeType::Namespace,
					NamespaceHandle{NamespaceHandle::INVALID_HANDLE}});
			current_scope_index_ = scopes_.size() - 1;
			publishPersistentScopeEnterIfEnabled(parent_id, ScopeType::Namespace, new_depth, NamespaceHandle{NamespaceHandle::INVALID_HANDLE});
			return;
		}
		enter_namespace(ns_handle);
	}

	void exit_scope() {
		if (current_scope_index_ == 0) {
			publishPersistentScopeCursorIfEnabled();
			return;
		}
		const ScopeMetadataView current_metadata = scopeMetadataAtIndex(current_scope_index_);
		if (!current_metadata.parent_id) {
			current_scope_index_ = 0;
			publishPersistentScopeCursorIfEnabled();
			return;
		}
		current_scope_index_ = current_metadata.parent_id.value - 1;
		publishPersistentScopeCursorIfEnabled();
	}

	// Add a using directive to the current scope
	void add_using_directive(std::span<const StringType<>> namespace_path) {
		if (scopes_.empty())
			return;

		Scope& current_scope = scopes_[current_scope_index_];
		NamespaceHandle namespace_handle = resolve_namespace_handle_impl(namespace_path);
		if (namespace_handle.isValid()) {
			recordUsingDirectiveAppend(current_scope_index_);
			current_scope.using_directive_paths.push_back(namespace_handle);
		}
	}

	void add_using_directive(NamespaceHandle namespace_handle) {
		if (scopes_.empty())
			return;
		if (!namespace_handle.isValid())
			return;

		Scope& current_scope = scopes_[current_scope_index_];
		recordUsingDirectiveAppend(current_scope_index_);
		current_scope.using_directive_paths.push_back(namespace_handle);
	}

	// Add a using declaration to the current scope
	void add_using_declaration(std::string_view local_name, std::span<const StringType<>> namespace_path, std::string_view original_name) {
		if (scopes_.empty())
			return;

		Scope& current_scope = scopes_[current_scope_index_];
		std::string_view key = intern_string(local_name);
		std::string_view orig_name = intern_string(original_name);
		NamespaceHandle namespace_handle = resolve_namespace_handle_impl(namespace_path);
		if (!namespace_handle.isValid()) {
			// Failed to resolve a namespace handle for this declaration; skip insertion.
			FLASH_LOG(Symbols, Error, "Using declaration handle creation failed for '", local_name, "' (invalid namespace path)");
			return;
		}
		recordUsingDeclarationMutation(current_scope_index_, key);
		update_or_insert(current_scope.using_declarations_handles, key, std::make_pair(namespace_handle, orig_name));

		// Materialize the referenced declaration(s) into the current scope so they
		// participate in ordinary lookup and overload-set formation. At namespace
		// scope this merges into namespace_symbols_ ([namespace.udecl]); elsewhere
		// into scope.symbols.
		materialize_using_declaration_symbols(current_scope, key, namespace_handle, orig_name);
	}

	void add_using_declaration(std::string_view local_name, NamespaceHandle namespace_handle, std::string_view original_name) {
		if (scopes_.empty())
			return;
		if (!namespace_handle.isValid())
			return;

		Scope& current_scope = scopes_[current_scope_index_];
		std::string_view key = intern_string(local_name);
		std::string_view orig_name = intern_string(original_name);
		recordUsingDeclarationMutation(current_scope_index_, key);
		update_or_insert(current_scope.using_declarations_handles, key, std::make_pair(namespace_handle, orig_name));

		// Materialize the referenced declaration(s) into the current scope so they
		// participate in ordinary lookup and overload-set formation. At namespace
		// scope this merges into namespace_symbols_ ([namespace.udecl]); elsewhere
		// into scope.symbols.
		materialize_using_declaration_symbols(current_scope, key, namespace_handle, orig_name);
	}

	// Add a namespace alias to the current scope
	void add_namespace_alias(std::string_view alias, std::span<const StringType<>> target_namespace) {
		if (scopes_.empty())
			return;

		Scope& current_scope = scopes_[current_scope_index_];
		std::string_view key = intern_string(alias);
		NamespaceHandle target_handle = resolve_namespace_handle_impl(target_namespace);
		if (!target_handle.isValid()) {
			StringBuilder target_name;
			for (size_t i = 0; i < target_namespace.size(); ++i) {
				if (i > 0) {
					target_name.append("::");
				}
#if USE_OLD_STRING_APPROACH
				target_name.append(target_namespace[i]);
#else
				target_name.append(target_namespace[i].view());
#endif
			}
			FLASH_LOG(Symbols, Error, "Namespace alias handle creation failed for '", alias, "' -> '", target_name.commit(), "'");
			return;
		}
		recordNamespaceAliasMutation(current_scope_index_, key);
		update_or_insert(current_scope.namespace_aliases, key, target_handle);
	}

	void add_namespace_alias(std::string_view alias, NamespaceHandle target_namespace) {
		if (scopes_.empty())
			return;
		if (!target_namespace.isValid())
			return;

		Scope& current_scope = scopes_[current_scope_index_];
		std::string_view key = intern_string(alias);
		recordNamespaceAliasMutation(current_scope_index_, key);
		update_or_insert(current_scope.namespace_aliases, key, target_namespace);
	}

	// Lookup a qualified identifier (e.g., "std::print" or "A::B::func")
	// Takes a span/vector of namespace components instead of building a concatenated string
	// If namespaces is empty, looks in the global namespace (for ::identifier syntax)
	std::optional<ASTNode> lookup_qualified(NamespaceHandle namespace_handle, std::string_view identifier) const {
		StringHandle key = StringTable::getOrInternStringHandle(identifier);
		return lookup_qualified(namespace_handle, key);
	}

	std::optional<ASTNode> lookup_qualified(NamespaceHandle namespace_handle, StringHandle identifier) const {
		return lookup_qualified_first(namespace_handle, identifier);
	}

	bool has_namespace_symbols(NamespaceHandle namespace_handle) const {
		if (!namespace_handle.isValid()) {
			return false;
		}
		return namespace_symbols_.find(namespace_handle) != namespace_symbols_.end();
	}

	// Look up a symbol using QualifiedIdentifier.
	// If the QualifiedIdentifier has a namespace, uses lookup_qualified.
	// Otherwise, falls back to regular unqualified lookup.
	std::optional<ASTNode> lookup_qualified(QualifiedIdentifier qi) const {
		if (qi.namespace_handle.isValid()) {
			return lookup_qualified(qi.namespace_handle, qi.identifier_handle);
		}
		return lookup(StringTable::getStringView(qi.identifier_handle), get_current_scope_handle());
	}

	template <typename StringContainer>
	std::optional<ASTNode> lookup_qualified(const StringContainer& namespaces, std::string_view identifier) const {
		return lookup_qualified(resolve_namespace_handle_impl(namespaces), identifier);
	}

	// Get the current namespace name (empty if not in a namespace)
	std::string_view get_current_namespace() const {
		for (std::size_t scope_index = current_scope_index_; scope_index < scopes_.size();) {
			const ScopeMetadataView metadata = scopeMetadataAtIndex(scope_index);
			if (metadata.scope_type == ScopeType::Namespace) {
				const Scope& scope = scopes_[scope_index];
				if (!scope.namespace_name.isValid()) {
					return "";
				}
				return StringTable::getStringView(scope.namespace_name);
			}
			if (!metadata.parent_id) {
				break;
			}
			scope_index = metadata.parent_id.value - 1;
		}
		return "";
	}

	NamespaceHandle get_current_namespace_handle() const {
		for (std::size_t scope_index = current_scope_index_; scope_index < scopes_.size();) {
			const ScopeMetadataView metadata = scopeMetadataAtIndex(scope_index);
			if (metadata.scope_type == ScopeType::Namespace) {
				return metadata.namespace_handle;
			}
			if (!metadata.parent_id) {
				break;
			}
			scope_index = metadata.parent_id.value - 1;
		}
		return NamespaceRegistry::GLOBAL_NAMESPACE;
	}

	// Find the namespace where a specific function declaration is registered.
	// Used by codegen to restore proper namespace context in deferred generation paths.
	std::optional<NamespaceHandle> find_namespace_of_function(const FunctionDeclarationNode& function_node) const {
		auto matches_function = [&](const FunctionDeclarationNode& candidate) -> bool {
			if (&candidate == &function_node) {
				return true;
			}
			if (candidate.is_member_function() != function_node.is_member_function()) {
				return false;
			}
			if (candidate.parent_struct_name() != function_node.parent_struct_name()) {
				return false;
			}
			if (candidate.parameter_nodes().size() != function_node.parameter_nodes().size()) {
				return false;
			}
			if (candidate.decl_node().identifier_token().value() != function_node.decl_node().identifier_token().value()) {
				return false;
			}
			if (candidate.has_mangled_name() && function_node.has_mangled_name()) {
				return candidate.mangled_name() == function_node.mangled_name();
			}
			return true;
		};

		// Match by identity/signature and require uniqueness across namespaces.
		std::optional<NamespaceHandle> matched_namespace;
		bool ambiguous = false;

		auto search_map = [&](const std::unordered_map<NamespaceHandle, std::unordered_map<StringHandle, std::vector<ASTNode>>>& sym_map) {
			for (const auto& [ns_handle, symbol_map] : sym_map) {
				for (const auto& symbol_entry : symbol_map) {
					const auto& nodes = symbol_entry.second;
					for (const auto& candidate : nodes) {
						const FunctionDeclarationNode* func_node = nullptr;
						if (candidate.is<FunctionDeclarationNode>()) {
							func_node = &candidate.as<FunctionDeclarationNode>();
						} else if (candidate.is<TemplateFunctionDeclarationNode>()) {
							const auto& tmpl = candidate.as<TemplateFunctionDeclarationNode>();
							if (tmpl.function_declaration().is<FunctionDeclarationNode>()) {
								func_node = &tmpl.function_declaration().as<FunctionDeclarationNode>();
							}
						}
						if (func_node && matches_function(*func_node)) {
							if (matched_namespace.has_value() && *matched_namespace != ns_handle) {
								ambiguous = true;
								break;
							}
							matched_namespace = ns_handle;
						}
					}
					if (ambiguous)
						break;
				}
				if (ambiguous)
					break;
			}
		};

		search_map(namespace_symbols_);
		if (!ambiguous)
			search_map(adl_only_symbols_);
		if (!ambiguous && matched_namespace.has_value()) {
			return matched_namespace;
		}
		return std::nullopt;
	}

	// Get all using directives from the current scope and all enclosing scopes as handles.
	std::vector<NamespaceHandle> get_current_using_directive_handles() const {
		std::vector<NamespaceHandle> result;
		for (std::size_t scope_index = current_scope_index_; scope_index < scopes_.size();) {
			const Scope& scope = scopes_[scope_index];
			for (const auto& using_dir : scope.using_directive_paths) {
				if (using_dir.isValid()) {
					result.push_back(using_dir);
				}
			}
			const ScopeMetadataView metadata = scopeMetadataAtIndex(scope_index);
			if (!metadata.parent_id) {
				break;
			}
			scope_index = metadata.parent_id.value - 1;
		}
		return result;
	}

	// Get all using declarations from the current scope and all enclosing scopes as handles.
	// Inner scopes shadow outer scopes - declarations in nested scopes override parent scopes for the same local_name.
	// Returns a map of local_name -> (namespace_handle, original_name)
	std::unordered_map<std::string_view, std::pair<NamespaceHandle, std::string_view>> get_current_using_declaration_handles() const {
		std::unordered_map<std::string_view, std::pair<NamespaceHandle, std::string_view>> result;
		std::vector<std::size_t> active_chain;
		for (std::size_t scope_index = current_scope_index_; scope_index < scopes_.size();) {
			active_chain.push_back(scope_index);
			const ScopeMetadataView metadata = scopeMetadataAtIndex(scope_index);
			if (!metadata.parent_id) {
				break;
			}
			scope_index = metadata.parent_id.value - 1;
		}
		for (std::size_t chain_index = 0; chain_index < active_chain.size(); ++chain_index) {
			const Scope& scope = scopes_[active_chain[chain_index]];
			for (const auto& [local_name, target_info] : scope.using_declarations_handles) {
				if (result.find(local_name) == result.end()) {
					result[local_name] = target_info;
				}
			}
		}
		return result;
	}

	// Lookup a nested class by qualified name (e.g., "Outer::Inner")
	std::optional<ASTNode> lookup_nested_class(std::string_view outer_class, StringHandle inner_class) const {
		// First find the outer class
		auto outer = lookup(outer_class);
		if (!outer.has_value() || !outer->is<StructDeclarationNode>()) {
			return std::nullopt;
		}

		// Search nested classes
		const auto& struct_node = outer->as<StructDeclarationNode>();
		for (const auto& nested : struct_node.nested_classes()) {
			if (nested.is<StructDeclarationNode>()) {
				const auto& nested_struct = nested.as<StructDeclarationNode>();
				if (nested_struct.name() == inner_class) {
					return nested;
				}
			}
		}

		return std::nullopt;
	}

	void clear() {
		if (!publication_transaction_marks_.empty()) {
			throw InternalError("SymbolTable: clear during publication transaction");
		}
		scopes_.clear();
		scope_metadata_.clear();
		scopes_.emplace_back();
		appendScopeMetadata(makeInitialGlobalScopeMetadata());
		current_scope_index_ = 0;
		last_lookup_scope_id_ = ScopeId{};
		last_declaring_scope_id_ = ScopeId{};
		namespace_symbols_.clear();
		adl_only_symbols_.clear();
		adl_only_function_names_.clear();
		interned_strings_.clear();
		// Recreate the string allocator to fully release all memory
		string_allocator_ = ChunkedStringAllocator(64 * 1024);
		resetPersistentScopesIfEnabled();
	}

	// Mutation validation only: corrupt legacy scope metadata without touching ScopeRecord.
	void mutateLegacyScopeMetadataForTest(
		ScopeId scope_id,
		ScopeType scope_type,
		ScopeId parent_id,
		uint32_t depth,
		NamespaceHandle namespace_handle) {
		if (!scope_id || scope_id.value > scopes_.size()) {
			throw InternalError("SymbolTable: test scope metadata mutation out of range");
		}
		ScopeMetadataView& metadata = scope_metadata_[scope_id.value - 1];
		metadata.scope_type = scope_type;
		metadata.parent_id = parent_id;
		metadata.depth = depth;
		metadata.namespace_handle = namespace_handle;
	}

private:
	void clearPersistentScopePublicationBinding() noexcept;

	struct PublicationCheckpoint {
		size_t mutation_count;
		size_t scope_count;
		size_t current_scope_index;
		ScopeId last_lookup_scope;
		ScopeId last_declaring_scope;
	};

	enum class PublicationMutationKind : uint8_t {
		ScopeSymbols,
		NamespaceSymbols,
		AdlOnlySymbols,
		NamespaceBucketInsertion,
		AdlOnlyBucketInsertion,
		AdlOnlyNameInsertion,
		UsingDirectiveAppend,
		UsingDeclaration,
		NamespaceAlias,
		TypeSpecifierArrayNormalization,
	};

	struct PublicationMutation {
		PublicationMutationKind kind = PublicationMutationKind::ScopeSymbols;
		std::size_t scope_index = 0;
		NamespaceHandle namespace_handle{};
		std::string_view scope_key;
		StringHandle namespace_key{};
		bool existed = false;
		std::size_t previous_size = 0;
		bool replaced_node = false;
		std::size_t node_index = 0;
		ASTNode previous_node;
		std::pair<NamespaceHandle, std::string_view> previous_using_declaration{};
		NamespaceHandle previous_namespace_alias{};
	};

	// TypeSpecifierNode is much larger than a normal journal entry, so keep its
	// occasional full snapshot in a side vector and let the ordered mutation log
	// retain only the node handle. This mutation shares the same undo order as
	// symbol-map changes that may happen during the same redeclaration.
	void recordTypeSpecifierArrayNormalization(TypeSpecifierNode& type) {
		if (publication_transaction_marks_.empty()) {
			return;
		}
		previous_type_specifier_states_.push_back(type);
		PublicationMutation mutation;
		mutation.kind = PublicationMutationKind::TypeSpecifierArrayNormalization;
		mutation.previous_node = ASTNode(&type);
		try {
			recordPublicationMutation(std::move(mutation));
		} catch (...) {
			previous_type_specifier_states_.pop_back();
			throw;
		}
	}

	void recordPublicationMutation(PublicationMutation mutation) {
		if (!publication_transaction_marks_.empty()) {
			publication_mutations_.push_back(std::move(mutation));
		}
	}

	void recordScopeSymbolsMutation(std::size_t scope_index, std::string_view key) {
		if (publication_transaction_marks_.empty()) {
			return;
		}
		PublicationMutation mutation;
		mutation.kind = PublicationMutationKind::ScopeSymbols;
		mutation.scope_index = scope_index;
		mutation.scope_key = key;
		const auto found = scopes_[scope_index].symbols.find(key);
		if (found != scopes_[scope_index].symbols.end()) {
			mutation.existed = true;
			mutation.previous_size = found->second.size();
		}
		recordPublicationMutation(std::move(mutation));
	}

	void recordScopeSymbolReplacement(
		std::size_t scope_index,
		std::string_view key,
		std::size_t node_index) {
		if (publication_transaction_marks_.empty()) {
			return;
		}
		PublicationMutation mutation;
		mutation.kind = PublicationMutationKind::ScopeSymbols;
		mutation.scope_index = scope_index;
		mutation.scope_key = key;
		auto found = scopes_[scope_index].symbols.find(key);
		if (found == scopes_[scope_index].symbols.end() || node_index >= found->second.size()) {
			throw InternalError("SymbolTable: cannot journal replacement of missing scope symbol");
		}
		mutation.existed = true;
		mutation.previous_size = found->second.size();
		mutation.replaced_node = true;
		mutation.node_index = node_index;
		mutation.previous_node = found->second[node_index];
		recordPublicationMutation(std::move(mutation));
	}

	void recordNamespaceSymbolsMutation(NamespaceHandle namespace_handle, StringHandle key) {
		if (publication_transaction_marks_.empty()) {
			return;
		}
		PublicationMutation mutation;
		mutation.kind = PublicationMutationKind::NamespaceSymbols;
		mutation.namespace_handle = namespace_handle;
		mutation.namespace_key = key;
		const auto namespace_it = namespace_symbols_.find(namespace_handle);
		if (namespace_it != namespace_symbols_.end()) {
			const auto found = namespace_it->second.find(key);
			if (found != namespace_it->second.end()) {
				mutation.existed = true;
				mutation.previous_size = found->second.size();
			}
		}
		recordPublicationMutation(std::move(mutation));
	}

	void recordNamespaceSymbolReplacement(
		NamespaceHandle namespace_handle,
		StringHandle key,
		std::size_t node_index) {
		if (publication_transaction_marks_.empty()) {
			return;
		}
		PublicationMutation mutation;
		mutation.kind = PublicationMutationKind::NamespaceSymbols;
		mutation.namespace_handle = namespace_handle;
		mutation.namespace_key = key;
		auto namespace_it = namespace_symbols_.find(namespace_handle);
		if (namespace_it == namespace_symbols_.end()) {
			throw InternalError("SymbolTable: cannot journal replacement in missing namespace");
		}
		auto found = namespace_it->second.find(key);
		if (found == namespace_it->second.end() || node_index >= found->second.size()) {
			throw InternalError("SymbolTable: cannot journal replacement of missing namespace symbol");
		}
		mutation.existed = true;
		mutation.previous_size = found->second.size();
		mutation.replaced_node = true;
		mutation.node_index = node_index;
		mutation.previous_node = found->second[node_index];
		recordPublicationMutation(std::move(mutation));
	}

	void recordAdlOnlySymbolsMutation(NamespaceHandle namespace_handle, StringHandle key) {
		if (publication_transaction_marks_.empty()) {
			return;
		}
		PublicationMutation mutation;
		mutation.kind = PublicationMutationKind::AdlOnlySymbols;
		mutation.namespace_handle = namespace_handle;
		mutation.namespace_key = key;
		const auto namespace_it = adl_only_symbols_.find(namespace_handle);
		if (namespace_it != adl_only_symbols_.end()) {
			const auto found = namespace_it->second.find(key);
			if (found != namespace_it->second.end()) {
				mutation.existed = true;
				mutation.previous_size = found->second.size();
			}
		}
		recordPublicationMutation(std::move(mutation));
	}

	std::unordered_map<StringHandle, std::vector<ASTNode>>& namespaceSymbolBucket(NamespaceHandle namespace_handle) {
		auto found = namespace_symbols_.find(namespace_handle);
		if (found == namespace_symbols_.end()) {
			PublicationMutation mutation;
			mutation.kind = PublicationMutationKind::NamespaceBucketInsertion;
			mutation.namespace_handle = namespace_handle;
			recordPublicationMutation(std::move(mutation));
			found = namespace_symbols_.try_emplace(namespace_handle).first;
		}
		return found->second;
	}

	std::unordered_map<StringHandle, std::vector<ASTNode>>& adlOnlySymbolBucket(NamespaceHandle namespace_handle) {
		auto found = adl_only_symbols_.find(namespace_handle);
		if (found == adl_only_symbols_.end()) {
			PublicationMutation mutation;
			mutation.kind = PublicationMutationKind::AdlOnlyBucketInsertion;
			mutation.namespace_handle = namespace_handle;
			recordPublicationMutation(std::move(mutation));
			found = adl_only_symbols_.try_emplace(namespace_handle).first;
		}
		return found->second;
	}

	void recordUsingDirectiveAppend(std::size_t scope_index) {
		if (publication_transaction_marks_.empty()) {
			return;
		}
		PublicationMutation mutation;
		mutation.kind = PublicationMutationKind::UsingDirectiveAppend;
		mutation.scope_index = scope_index;
		mutation.previous_size = scopes_[scope_index].using_directive_paths.size();
		recordPublicationMutation(std::move(mutation));
	}

	void recordUsingDeclarationMutation(std::size_t scope_index, std::string_view key) {
		if (publication_transaction_marks_.empty()) {
			return;
		}
		PublicationMutation mutation;
		mutation.kind = PublicationMutationKind::UsingDeclaration;
		mutation.scope_index = scope_index;
		mutation.scope_key = key;
		const auto found = scopes_[scope_index].using_declarations_handles.find(key);
		if (found != scopes_[scope_index].using_declarations_handles.end()) {
			mutation.existed = true;
			mutation.previous_using_declaration = found->second;
		}
		recordPublicationMutation(std::move(mutation));
	}

	void recordNamespaceAliasMutation(std::size_t scope_index, std::string_view key) {
		if (publication_transaction_marks_.empty()) {
			return;
		}
		PublicationMutation mutation;
		mutation.kind = PublicationMutationKind::NamespaceAlias;
		mutation.scope_index = scope_index;
		mutation.scope_key = key;
		const auto found = scopes_[scope_index].namespace_aliases.find(key);
		if (found != scopes_[scope_index].namespace_aliases.end()) {
			mutation.existed = true;
			mutation.previous_namespace_alias = found->second;
		}
		recordPublicationMutation(std::move(mutation));
	}


	void undoPublicationMutation(PublicationMutation& mutation) {
		switch (mutation.kind) {
		case PublicationMutationKind::ScopeSymbols:
			restoreSymbolEntry(scopes_[mutation.scope_index].symbols, mutation.scope_key, mutation);
			break;
		case PublicationMutationKind::NamespaceSymbols:
			restoreNamespaceSymbolEntry(namespace_symbols_, mutation);
			break;
		case PublicationMutationKind::AdlOnlySymbols:
			restoreNamespaceSymbolEntry(adl_only_symbols_, mutation);
			break;
		case PublicationMutationKind::NamespaceBucketInsertion: {
			auto found = namespace_symbols_.find(mutation.namespace_handle);
			if (found != namespace_symbols_.end()) {
				if (!found->second.empty()) {
					throw InternalError("SymbolTable: namespace bucket rollback order is invalid");
				}
				namespace_symbols_.erase(found);
			}
			break;
		}
		case PublicationMutationKind::AdlOnlyBucketInsertion: {
			auto found = adl_only_symbols_.find(mutation.namespace_handle);
			if (found != adl_only_symbols_.end()) {
				if (!found->second.empty()) {
					throw InternalError("SymbolTable: ADL-only bucket rollback order is invalid");
				}
				adl_only_symbols_.erase(found);
			}
			break;
		}
		case PublicationMutationKind::AdlOnlyNameInsertion:
			adl_only_function_names_.erase(mutation.namespace_key);
			break;
		case PublicationMutationKind::UsingDirectiveAppend:
			scopes_[mutation.scope_index].using_directive_paths.resize(mutation.previous_size);
			break;
		case PublicationMutationKind::UsingDeclaration: {
			auto& declarations = scopes_[mutation.scope_index].using_declarations_handles;
			if (mutation.existed) {
				declarations.find(mutation.scope_key)->second = mutation.previous_using_declaration;
			} else {
				declarations.erase(mutation.scope_key);
			}
			break;
		}
		case PublicationMutationKind::NamespaceAlias: {
			auto& aliases = scopes_[mutation.scope_index].namespace_aliases;
			if (mutation.existed) {
				aliases.find(mutation.scope_key)->second = mutation.previous_namespace_alias;
			} else {
				aliases.erase(mutation.scope_key);
			}
			break;
		}
		case PublicationMutationKind::TypeSpecifierArrayNormalization:
			if (previous_type_specifier_states_.empty()) {
				throw InternalError("SymbolTable: type normalization rollback state is missing");
			}
			mutation.previous_node.as<TypeSpecifierNode>() =
				std::move(previous_type_specifier_states_.back());
			previous_type_specifier_states_.pop_back();
			break;
		}
	}

	void restoreNamespaceSymbolEntry(
		std::unordered_map<NamespaceHandle, std::unordered_map<StringHandle, std::vector<ASTNode>>>& symbols,
		PublicationMutation& mutation) {
		auto namespace_it = symbols.find(mutation.namespace_handle);
		if (namespace_it == symbols.end()) {
			if (mutation.existed) {
				throw InternalError("SymbolTable: published namespace symbol disappeared before rollback");
			}
			return;
		}
		restoreSymbolEntry(namespace_it->second, mutation.namespace_key, mutation);
	}

	template <typename Map, typename Key>
	void restoreSymbolEntry(Map& symbols, const Key& key, PublicationMutation& mutation) {
		auto found = symbols.find(key);
		if (mutation.existed) {
			if (found == symbols.end()) {
				throw InternalError("SymbolTable: published symbol disappeared before rollback");
			}
			if (mutation.replaced_node) {
				if (mutation.node_index >= found->second.size()) {
					throw InternalError("SymbolTable: replaced symbol disappeared before rollback");
				}
				found->second[mutation.node_index] = mutation.previous_node;
			} else {
				if (found->second.size() < mutation.previous_size) {
					throw InternalError("SymbolTable: appended symbols disappeared before rollback");
				}
				found->second.resize(mutation.previous_size);
			}
		} else if (found != symbols.end()) {
			symbols.erase(found);
		}
	}

	ScopeMetadataView scopeMetadataAtIndex(std::size_t scope_index) const {
		return readScopeMetadata(*this, ScopeId{static_cast<uint32_t>(scope_index + 1)});
	}
	void validateScopeEntryIfEnabled() const {
		if (!publish_persistent_scopes_) return;
		validatePersistentScopeEnter(*this, ScopeId{static_cast<uint32_t>(scopes_.size() + 1u)}, currentScopeId());
	}

	void publishPersistentScopeEnterIfEnabled(
		ScopeId parent_id,
		ScopeType scope_type,
		uint32_t depth,
		NamespaceHandle namespace_handle) {
		if (!publish_persistent_scopes_) {
			return;
		}
		publishPersistentScopeEnter(
			*this,
			currentScopeId(),
			parent_id,
			scope_type,
			depth,
			namespace_handle);
	}

	void publishPersistentScopeCursorIfEnabled() {
		if (!publish_persistent_scopes_) {
			return;
		}
		publishPersistentScopeCursor(*this, currentScopeId());
	}

	void resetPersistentScopesIfEnabled() {
		if (!publish_persistent_scopes_) {
			return;
		}
		resetPersistentScopes(*this);
	}

	static ScopeMetadataView makeInitialGlobalScopeMetadata() {
		return ScopeMetadataView{
			ScopeId{},
			1u,
			ScopeType::Global,
			NamespaceHandle{NamespaceHandle::INVALID_HANDLE}};
	}

	void appendScopeMetadata(ScopeMetadataView metadata) {
		if (scope_metadata_.size() + 1 != scopes_.size()) {
			throw InternalError("SymbolTable: scope metadata out of sync with scopes");
		}
		scope_metadata_.push_back(metadata);
	}

	std::vector<Scope> scopes_ = {Scope{}};
	std::vector<ScopeMetadataView> scope_metadata_ = {makeInitialGlobalScopeMetadata()};
	std::size_t current_scope_index_ = 0;
	mutable ScopeId last_lookup_scope_id_;
	ScopeId last_declaring_scope_id_;
	bool publish_persistent_scopes_ = false;
	FrontendContext* persistent_scope_publication_context_ = nullptr;
	// Persistent map of namespace contents
	// Uses NamespaceHandle as key to avoid string concatenation
	// Maps: namespace_handle -> (symbol_name -> vector<ASTNode>) to support overloading
	std::unordered_map<NamespaceHandle, std::unordered_map<StringHandle, std::vector<ASTNode>>> namespace_symbols_;
	// ADL-only symbols (hidden friends): not visible to ordinary unqualified lookup,
	// only reachable via lookup_adl() (C++20 [basic.lookup.argdep]).
	std::unordered_map<NamespaceHandle, std::unordered_map<StringHandle, std::vector<ASTNode>>> adl_only_symbols_;
	// Flat set of all ADL-only function name handles for O(1) is_adl_only_function_name() queries.
	std::unordered_set<StringHandle> adl_only_function_names_;
	std::vector<PublicationCheckpoint> publication_transaction_marks_;
	std::vector<PublicationMutation> publication_mutations_;
	std::vector<TypeSpecifierNode> previous_type_specifier_states_;

	// Dedicated string allocator for symbol table keys
	// Ensures string_view keys remain valid for the lifetime of the symbol table
	ChunkedStringAllocator string_allocator_{64 * 1024};	 // 64 KB chunks for symbol names

	// Set to track all interned strings for fast O(1) deduplication
	std::unordered_set<std::string_view> interned_strings_;
	DiagnosticEngine* diagnostics_ = nullptr;

	[[noreturn]] void throwAmbiguousQualifiedLookup(StringHandle identifier) const {
		const std::string message =
			"ambiguous lookup: '" + std::string(StringTable::getStringView(identifier)) +
			"' found in multiple inline namespaces";
		if (diagnostics_ != nullptr) {
			throw makeStructuredCompileError(
				*diagnostics_,
				DiagnosticId::AmbiguousQualifiedLookup,
				DiagnosticSeverity::Error,
				SourceLocation(),
				message,
				{});
		}
		throw CompileError(message);
	}

	// Recursively collect associated namespaces from a struct/class type and all
	// of its base classes (C++20 [basic.lookup.argdep]/2: "the associated classes
	// of a class type include ... all of its base classes").
	// The visited set (keyed by TypeIndex) prevents infinite loops from diamond
	// inheritance and avoids redundant work.
	template <typename NsCallback>
	static void collect_struct_associated_namespaces(const StructTypeInfo* si,
													 NsCallback&& ns_callback,
													 std::unordered_set<size_t>& visited_types) {
		if (!si)
			return;
		ns_callback(si->namespace_handle);
		for (const auto& base : si->base_classes) {
			const TypeInfo* base_ti = tryGetTypeInfo(base.type_index);
			if (!base_ti)
				continue;
			if (!visited_types.insert(base.type_index.index()).second)
				continue;
			const StructTypeInfo* bsi = base_ti->getStructInfo();
			collect_struct_associated_namespaces(bsi, ns_callback, visited_types);
		}
	}

	// Intern a string_view by checking if it already exists, or allocate it
	// Returns a string_view that is guaranteed to remain valid
	std::string_view intern_string(std::string_view str) {
		// Check if this string has already been interned (O(1) lookup)
		auto it = interned_strings_.find(str);
		if (it != interned_strings_.end()) {
			return *it;	// Return existing interned string
		}

		// String not found, allocate it using StringBuilder and add to set
		StringBuilder sb(string_allocator_);
		std::string_view interned = sb.append(str).commit();
		interned_strings_.insert(interned);
		return interned;
	}

	// First-match qualified lookup without allocating an overload vector.
	// Mirrors lookup_qualified_all's inline-child walk and ambiguity rule, but
	// returns only the first node (same as lookup_qualified historically did via [0]).
	std::optional<ASTNode> lookup_qualified_first(NamespaceHandle namespace_handle, StringHandle identifier) const {
		if (!namespace_handle.isValid()) {
			return std::nullopt;
		}
		const std::vector<ASTNode>* first_nodes = nullptr;
		gNamespaceRegistry.forEachInlineChildNamespace(namespace_handle, [&](NamespaceHandle visible_ns) {
			auto ns_it = namespace_symbols_.find(visible_ns);
			if (ns_it == namespace_symbols_.end()) {
				return;
			}
			auto symbol_it = ns_it->second.find(identifier);
			if (symbol_it == ns_it->second.end() || symbol_it->second.empty()) {
				return;
			}
			if (!first_nodes) {
				first_nodes = &symbol_it->second;
				return;
			}
			if (!is_pure_function_set(*first_nodes) || !is_pure_function_set(symbol_it->second)) {
				// C++20 [namespace.qual]: same ambiguity rule as lookup_qualified_all.
				throwAmbiguousQualifiedLookup(identifier);
			}
			// Pure function sets across inline namespaces merge into one overload set;
			// the first match's [0] is unchanged, so nothing further is needed here.
		});
		if (!first_nodes) {
			return std::nullopt;
		}
		return (*first_nodes)[0];
	}

	template <typename Map, typename Key, typename Value>
	void update_or_insert(Map& map, const Key& key, Value value) {
		auto it = map.find(key);
		if (it != map.end()) {
			it->second = std::move(value);
		} else {
			map.emplace(key, std::move(value));
		}
	}

	static bool is_pure_function_set(std::span<const ASTNode> nodes) {
		return !nodes.empty() && std::all_of(nodes.begin(), nodes.end(), [](const ASTNode& node) {
			return is_function_or_template_function(node);
		});
	}

	static bool contains_same_function_decl(std::span<const ASTNode> nodes, const ASTNode& candidate) {
		const FunctionDeclarationNode* candidate_func = get_function_decl_node(candidate);
		if (!candidate_func) {
			return false;
		}
		for (const auto& existing : nodes) {
			if (get_function_decl_node(existing) == candidate_func) {
				return true;
			}
		}
		return false;
	}

	static void append_unique_function_overloads(std::vector<ASTNode>& existing_nodes, std::span<const ASTNode> new_nodes) {
		for (const auto& node : new_nodes) {
			if (!contains_same_function_decl(existing_nodes, node)) {
				existing_nodes.push_back(node);
			}
		}
	}

	void materialize_using_declaration_symbols(Scope& current_scope, std::string_view key, NamespaceHandle namespace_handle, std::string_view original_name) {
		auto resolved_nodes = lookup_qualified_all(namespace_handle, original_name);
		if (resolved_nodes.empty()) {
			return;
		}

		// C++20 [namespace.udecl]: a using-declaration at namespace scope makes the
		// name a member of that namespace. Merge into namespace_symbols_ so ordinary
		// lookup (which probes that map first for Namespace scopes) sees the full
		// overload set. Block/function scopes stay local to scope.symbols.
		if (scopeMetadataAtIndex(current_scope_index_).scope_type == ScopeType::Namespace) {
			NamespaceHandle dest_ns = get_current_namespace_handle();
			StringHandle ns_key = StringTable::getOrInternStringHandle(key);
			auto& ns_symbols = namespaceSymbolBucket(dest_ns);
			auto ns_it = ns_symbols.find(ns_key);
			if (ns_it == ns_symbols.end()) {
				recordNamespaceSymbolsMutation(dest_ns, ns_key);
				ns_symbols[ns_key] = std::move(resolved_nodes);
				return;
			}

			if (!is_pure_function_set(ns_it->second) || !is_pure_function_set(resolved_nodes)) {
				return;
			}

			recordNamespaceSymbolsMutation(dest_ns, ns_key);
			append_unique_function_overloads(ns_it->second, resolved_nodes);
			return;
		}

		auto sym_it = current_scope.symbols.find(key);
		if (sym_it == current_scope.symbols.end()) {
			recordScopeSymbolsMutation(current_scope_index_, key);
			current_scope.symbols[key] = std::move(resolved_nodes);
			return;
		}

		if (!is_pure_function_set(sym_it->second) || !is_pure_function_set(resolved_nodes)) {
			return;
		}

		recordScopeSymbolsMutation(current_scope_index_, key);
		append_unique_function_overloads(sym_it->second, resolved_nodes);
	}

	// Using directives are stored as handles and checked in insertion order.
	// The first match is returned to match the legacy lookup behavior.
	std::optional<ASTNode> lookup_using_directives_first(const Scope& scope, std::string_view identifier) const {
		for (const auto& using_ns : scope.using_directive_paths) {
			auto result = lookup_qualified(using_ns, identifier);
			if (result.has_value()) {
				return result;
			}
		}
		return std::nullopt;
	}

	// Returns the first non-empty result to match the legacy lookup_all behavior.
	std::vector<ASTNode> lookup_all_using_directives_first(const Scope& scope, std::string_view identifier) const {
		std::vector<ASTNode> merged_overloads;
		for (const auto& using_ns : scope.using_directive_paths) {
			auto result = lookup_qualified_all(using_ns, identifier);
			if (result.empty()) {
				continue;
			}

			if (merged_overloads.empty()) {
				merged_overloads = std::move(result);
				continue;
			}

			if (!is_pure_function_set(merged_overloads) || !is_pure_function_set(result)) {
				return merged_overloads;
			}

			append_unique_function_overloads(merged_overloads, result);
		}
		return merged_overloads;
	}

	NamespaceHandle get_or_create_namespace_handle_from_path(std::span<const StringType<>> namespaces) const {
		NamespaceHandle current = NamespaceRegistry::GLOBAL_NAMESPACE;
		for (const auto& ns : namespaces) {
#if USE_OLD_STRING_APPROACH
			StringHandle name_handle = StringTable::getOrInternStringHandle(ns);
#else
			StringHandle name_handle = StringTable::getOrInternStringHandle(ns.view());
#endif
			current = gNamespaceRegistry.getOrCreateNamespace(current, name_handle);
			if (!current.isValid()) {
				return current;
			}
		}
		return current;
	}

public:
	// Exposed for parser namespace-handle resolution while preserving SymbolTable alias rules.
	// Set force_global=true for explicitly global-qualified names (e.g., ::ns::identifier).
	NamespaceHandle resolve_namespace_handle(std::span<const StringType<>> namespaces, bool force_global = false) const {
		if (namespaces.empty()) {
			return NamespaceRegistry::GLOBAL_NAMESPACE;
		}
		return resolve_namespace_handle_impl(namespaces, force_global);
	}

	NamespaceHandle resolve_namespace_handle(std::string_view qualified_namespace, bool force_global) const {
		if (qualified_namespace.empty()) {
			return NamespaceRegistry::GLOBAL_NAMESPACE;
		}

		bool effective_force_global = force_global;
		if (qualified_namespace.starts_with("::")) {
			effective_force_global = true;
			qualified_namespace.remove_prefix(2);
		}

		if (qualified_namespace.empty()) {
			return NamespaceRegistry::GLOBAL_NAMESPACE;
		}

		TemplateParamNameViewVector namespace_components;
		size_t start = 0;
		while (true) {
			size_t pos = qualified_namespace.find("::", start);
			std::string_view component = (pos == std::string_view::npos)
											 ? qualified_namespace.substr(start)
											 : qualified_namespace.substr(start, pos - start);
			if (!component.empty()) {
				namespace_components.push_back(component);
			}
			if (pos == std::string_view::npos) {
				break;
			}
			start = pos + 2;
		}

		if (namespace_components.empty()) {
			return NamespaceRegistry::GLOBAL_NAMESPACE;
		}

		return resolve_namespace_handle_impl(namespace_components, effective_force_global);
	}

	NamespaceHandle resolve_namespace_handle(std::string_view qualified_namespace) const {
		return resolve_namespace_handle(qualified_namespace, false);
	}

private:
	template <typename StringContainer>
	NamespaceHandle resolve_namespace_handle_impl(const StringContainer& namespaces, bool force_global = false) const {
		if (namespaces.empty()) {
			return NamespaceRegistry::GLOBAL_NAMESPACE;
		}

		std::string_view first_component(namespaces[0]);
		if (auto alias_handle = resolve_namespace_alias_handle(first_component); alias_handle.has_value()) {
			return append_namespace_components(*alias_handle, namespaces, 1);
		}

		// Try resolving relative to the current namespace first (C++ unqualified lookup).
		// E.g., inside namespace outer, "inner::type" should resolve to "outer::inner::type".
		// Walk up the namespace hierarchy: in std::__cxx11, try std::__cxx11::inner, then std::inner.
		// Skip this for explicitly global-qualified names (::ns::identifier).
		if (!force_global) {
			NamespaceHandle current_ns = get_current_namespace_handle();
			StringHandle first_handle = StringTable::getOrInternStringHandle(first_component);
			while (!current_ns.isGlobal()) {
				NamespaceHandle child = gNamespaceRegistry.lookupNamespace(current_ns, first_handle);
				if (child.isValid()) {
					return append_namespace_components(child, namespaces, 1);
				}
				current_ns = gNamespaceRegistry.getParent(current_ns);
			}
		}

		return append_namespace_components(NamespaceRegistry::GLOBAL_NAMESPACE, namespaces, 0);
	}

	template <typename StringContainer>
	NamespaceHandle append_namespace_components(NamespaceHandle current,
												const StringContainer& namespaces,
												size_t start_index) const {
		for (size_t i = start_index; i < namespaces.size(); ++i) {
			StringHandle name_handle = StringTable::getOrInternStringHandle(std::string_view(namespaces[i]));
			current = gNamespaceRegistry.getOrCreateNamespace(current, name_handle);
			if (!current.isValid()) {
				return current;
			}
		}
		return current;
	}

	std::optional<NamespaceHandle> resolve_namespace_alias_handle(std::string_view alias) const {
		for (std::size_t scope_index = current_scope_index_; scope_index < scopes_.size();) {
			const Scope& scope = scopes_[scope_index];
			auto alias_handle_it = scope.namespace_aliases.find(alias);
			if (alias_handle_it != scope.namespace_aliases.end()) {
				return alias_handle_it->second;
			}
			const ScopeMetadataView metadata = scopeMetadataAtIndex(scope_index);
			if (!metadata.parent_id) {
				break;
			}
			scope_index = metadata.parent_id.value - 1;
		}
		return std::nullopt;
	}
};

// ============================================================================
// Qualified Name Builder Utilities
// ============================================================================
// These functions consolidate the repeated pattern of building qualified names
// by joining namespace components with "::" and appending a final identifier.
//
// They replace scattered code like:
//   StringBuilder sb;
//   for (const auto& ns : namespace_path) { sb.append(ns).append("::"); }
//   sb.append(name);
//   std::string_view qualified = sb.commit();
// ============================================================================

/**
 * @brief Build a qualified name from a container of string-like types
 * (e.g., from QualifiedIdentifierNode::namespaces()) and a final identifier.
 *
 * Namespace components can be std::string, StackString<>, or std::string_view.
 *
 * Example: buildQualifiedNameFromStrings({"std", "chrono"}, "seconds") -> "std::chrono::seconds"
 */
template <typename StringContainer>
inline StringHandle buildQualifiedNameFromStrings(const StringContainer& namespaces, StringHandle name) {
	if (namespaces.empty()) {
		return name;
	}
	StringBuilder qualified(gTemporaryChunkedStringAllocator);
	for (const std::string_view component : namespaces) {
		qualified.append(component).append("::");
	}
	qualified.append(name);
	return StringTable::getOrInternStringHandle(qualified);
}

template <typename StringContainer>
inline std::string_view buildQualifiedNameFromStrings(const StringContainer& namespaces, std::string_view name) {
	if (namespaces.empty()) {
		return name;
	}
	return buildQualifiedNameFromStrings(namespaces, StringTable::getOrInternStringHandle(name)).view();
}

/**
 * @brief Build a qualified name from a NamespaceHandle and a final identifier.
 * 
 * Example: buildQualifiedNameFromHandle(handle_for_std, "print") -> "std::print"
 */
inline std::string_view buildQualifiedNameFromHandle(NamespaceHandle ns_handle, std::string_view name) {
	StringHandle name_handle = StringTable::getOrInternStringHandle(name);
	StringHandle qualified_handle = gNamespaceRegistry.buildQualifiedIdentifier(ns_handle, name_handle);
	return StringTable::getStringView(qualified_handle);
}

// Forward declaration for use in validateQualifiedNamespace
extern SymbolTable gSymbolTable;

/**
 * @brief Validate that a namespace handle refers to a known scope (declared namespace or class name).
 * Returns true if the namespace is valid (global, declared as namespace, or known as a class/struct type),
 * false if the identifier is completely unknown.
 *
 * @param in_template_context If true, also accepts qualifiers that are symbols in scope
 *        (e.g., type aliases like "using pointer = _Ptr;" in a template struct body).
 */
inline bool validateQualifiedNamespace(NamespaceHandle ns_handle, [[maybe_unused]] const Token& error_token,
									   bool in_template_context = false) {
	if (!ns_handle.isValid() || ns_handle.isGlobal()) {
		return true;
	}
	// Check if the root namespace was explicitly declared
	NamespaceHandle root = gNamespaceRegistry.getRootNamespace(ns_handle);
	if (gNamespaceRegistry.isDeclared(root)) {
		return true;
	}
	// Also accept if the root name refers to a known type (struct/class with static members)
	std::string_view root_name = gNamespaceRegistry.getName(root);
	StringHandle root_handle = StringTable::getOrInternStringHandle(root_name);
	if (getTypesByNameMap().find(root_handle) != getTypesByNameMap().end()) {
		return true;
	}
	// In template contexts, accept qualifiers that are symbols in scope (e.g., type aliases)
	if (in_template_context) {
		return true;
	}
	// Also accept if the root name is a known symbol (e.g., a type alias like "using pointer = _Ptr;")
	if (gSymbolTable.lookup(root_name).has_value()) {
		return true;
	}
	return false;
}

/**
 * @brief Build a full qualified name by joining all namespace components with "::".
 * This is used when you have multiple components and want to join them all.
 * 
 * Example: buildFullQualifiedName({"A", "B", "C"}) -> "A::B::C"
 * (Note: different from buildQualifiedName which appends "::" after each namespace before the name)
 */
template <typename StringContainer>
inline std::string_view buildFullQualifiedName(const StringContainer& components) {
	if (components.empty()) {
		return "";
	}

	std::vector<StringHandle> handles;
	handles.reserve(components.size());
	for (const auto& component : components) {
#if USE_OLD_STRING_APPROACH
		handles.push_back(StringTable::getOrInternStringHandle(component));
#else
		handles.push_back(StringTable::getOrInternStringHandle(component.view()));
#endif
	}
	StringHandle qualified_handle = gNamespaceRegistry.buildQualifiedIdentifier(handles);
	return StringTable::getStringView(qualified_handle);
}

extern SymbolTable gSymbolTable;
