#pragma once
#include "TemplateRegistry_Pattern.h"
#include <span>

class Parser;
bool specializationPatternConstraintsSatisfied(const TemplatePattern& pattern, std::span<const TemplateBinding> bindings, Parser& parser);
[[noreturn]] void throwAmbiguousClassTemplatePartialSpecialization(Parser& parser, std::string_view template_name);

class TemplateRegistry {
private:
	// A default-constructed CachedInstantiation (empty node, invalid class type) is
	// a tombstone for an instantiation created and rolled back inside a transaction.
	// The flat-storage inventory enables no per-key erase site here, so tombstones
	// remain allocated until TemplateRegistry::clear() but are ignored by readers.
	struct CachedInstantiation {
		ASTNode node;
		TypeIndex class_type;
	};
	struct JournalMark {
		size_t instantiations = 0;
		size_t outer_bindings = 0;
	};
	struct InstantiationJournalEntry {
		FlashCpp::TemplateInstantiationKey key;
		bool had_previous = false;
		CachedInstantiation previous;
	};
	struct OuterBindingJournalEntry {
		StringHandle key;
		bool had_previous = false;
		OuterTemplateBinding previous;
	};
	std::vector<InstantiationJournalEntry> instantiation_journal_;
	std::vector<OuterBindingJournalEntry> outer_binding_journal_;
	std::vector<JournalMark> journal_marks_;

	void journalInstantiationMutation(const FlashCpp::TemplateInstantiationKey& key) {
		if (journal_marks_.empty()) {
			return;
		}
		instantiation_journal_.emplace_back();
		InstantiationJournalEntry& entry = instantiation_journal_.back();
		entry.key = key;
		TypeIndex previous_class_type{};
		if (const std::optional<ASTNode> previous_node = getInstantiation(key, previous_class_type); previous_node.has_value()) {
			entry.had_previous = true;
			entry.previous = {*previous_node, previous_class_type};
		}
	}
	void setInstantiationSlot(const FlashCpp::TemplateInstantiationKey& key, ASTNode node, TypeIndex class_type) {
		instantiations_[key] = {node, class_type};
	}
	bool hasInstantiationEntry(const FlashCpp::TemplateInstantiationKey& key) const {
		return instantiations_.find(key) != instantiations_.end();
	}

public:
	using OuterTemplateBindingMap = std::unordered_map<StringHandle, OuterTemplateBinding, StringHandleHash, std::equal_to<>>;
	using OuterTemplateBindingNode = OuterTemplateBindingMap::node_type;
	class ScopedOuterTemplateBinding {
	public:
		ScopedOuterTemplateBinding(TemplateRegistry& registry, StringHandle name, bool enabled)
			: registry_(registry), name_(name), enabled_(enabled) {
			if (!enabled_) return;
			if (!registry_.journal_marks_.empty()) {
				registry_.outer_binding_journal_.emplace_back();
				OuterBindingJournalEntry& entry = registry_.outer_binding_journal_.back();
				entry.key = name_;
				if (auto existing = registry_.outer_template_bindings_.find(name_); existing != registry_.outer_template_bindings_.end()) {
					entry.had_previous = true;
					entry.previous = existing->second;
				}
			}
			previous_ = registry_.outer_template_bindings_.extract(name_);
			try {
				registry_.outer_template_bindings_.try_emplace(name_);
			} catch (...) {
				if (!previous_.empty()) registry_.outer_template_bindings_.insert(std::move(previous_));
				throw;
			}
		}
		ScopedOuterTemplateBinding(const ScopedOuterTemplateBinding&) = delete;
		ScopedOuterTemplateBinding& operator=(const ScopedOuterTemplateBinding&) = delete;
		~ScopedOuterTemplateBinding() {
			if (!enabled_) return;
			registry_.outer_template_bindings_.erase(name_);
			if (!previous_.empty()) registry_.outer_template_bindings_.insert(std::move(previous_));
		}
		OuterTemplateBinding& binding() { return registry_.outer_template_bindings_.at(name_); }
	private:
		TemplateRegistry& registry_;
		StringHandle name_;
		OuterTemplateBindingNode previous_;
		bool enabled_;
	};

	struct SpecializationPatternMatch {
		const TemplatePattern* pattern;
		ASTNode node;
		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>> substitutions;
		std::vector<TemplateBinding> bindings;
	};

	// Register a template function declaration
	void registerTemplate(std::string_view name, ASTNode template_node) {
		registerTemplate(StringTable::getOrInternStringHandle(name), template_node);
	}

	void registerTemplate(StringHandle name, ASTNode template_node) {
		// Track class template names separately so callers can ask "is this name a class
		// template?" without matching unrelated function templates that share the same
		// unqualified name.
		if (template_node.is<TemplateClassDeclarationNode>()) {
			class_template_names_.insert(name);

			// When registering a class template full definition, replace any existing
			// forward declaration (empty body) for the same name instead of appending.
			// This ensures lookupTemplate returns the full definition, not the forward decl.
			auto& entries = templates_[name];
			if (!entries.empty() && !isClassTemplateForwardDecl(template_node)) {
				for (size_t i = 0; i < entries.size(); ++i) {
					if (entries[i].is<TemplateClassDeclarationNode>() && isClassTemplateForwardDecl(entries[i])) {
						// Per C++ standard [temp.param]/11: default template arguments
						// may appear in a forward declaration but not be repeated in
						// the definition.  Merge defaults from the forward declaration
						// into the full definition so they are available at instantiation.
						mergeDefaultTemplateArgs(entries[i], template_node);
						entries[i] = template_node;
						return;
					}
				}
			}
		}
		if (template_node.is<TemplateFunctionDeclarationNode>()) {
			auto& entries = templates_[name];
			auto& new_template = template_node.as<TemplateFunctionDeclarationNode>();
			const FunctionDeclarationNode& new_function = new_template.function_decl_node();
			if (new_function.has_any_body_source()) {
				for (ASTNode& entry : entries) {
					if (!entry.is<TemplateFunctionDeclarationNode>()) {
						continue;
					}
					const auto& old_template = entry.as<TemplateFunctionDeclarationNode>();
					const FunctionDeclarationNode& old_function = old_template.function_decl_node();
					if (old_function.has_any_body_source()) {
						continue;
					}
					if (old_template.template_parameters().size() != new_template.template_parameters().size() ||
						old_function.parameter_nodes().size() != new_function.parameter_nodes().size()) {
						continue;
					}
					// Preserve TemplateDeclId across forward→definition replace so
					// signature-aware publication does not allocate a second id when
					// parameter spellings differ but arity matches.
					if (old_template.has_template_decl_id() && !new_template.has_template_decl_id()) {
						new_template.set_template_decl_id(old_template.template_decl_id());
					}
					mergeFunctionDefaultTemplateArgs(entry, template_node);
					entry = template_node;
					return;
				}
			}
		}
		templates_[name].push_back(template_node);
	}

	// Returns true if the given node is a TemplateClassDeclarationNode whose
	// underlying StructDeclarationNode was parsed from a forward declaration
	// like `template<typename T> struct Foo;` (semicolon instead of body).
	static bool isClassTemplateForwardDecl(const ASTNode& node) {
		if (!node.is<TemplateClassDeclarationNode>())
			return false;
		return node.as<TemplateClassDeclarationNode>().class_decl_node().is_forward_declaration();
	}

	// Merge default template arguments from a forward declaration into a full
	// definition.  Per C++ [temp.param]/11 defaults may appear on the first
	// declaration and must not be repeated on the definition.
	static void mergeDefaultTemplateArgs(const ASTNode& fwd_decl, ASTNode& full_def) {
		const auto& fwd_params = fwd_decl.as<TemplateClassDeclarationNode>().template_parameters();
		auto& def_params = full_def.as<TemplateClassDeclarationNode>().template_parameters();
		size_t count = std::min(fwd_params.size(), def_params.size());
		for (size_t i = 0; i < count; ++i) {
			const auto& fwd_p = fwd_params[i];
			auto& def_p = def_params[i];
			if (fwd_p.has_default() && !def_p.has_default()) {
				def_p.set_default_value(fwd_p.default_value());
			}
		}
	}

	static void mergeFunctionDefaultTemplateArgs(const ASTNode& fwd_decl, ASTNode& full_def) {
		const auto& fwd_params = fwd_decl.as<TemplateFunctionDeclarationNode>().template_parameters();
		auto& def_params = full_def.as<TemplateFunctionDeclarationNode>().template_parameters();
		size_t count = std::min(fwd_params.size(), def_params.size());
		for (size_t i = 0; i < count; ++i) {
			const auto& fwd_p = fwd_params[i];
			auto& def_p = def_params[i];
			if (fwd_p.has_default() && !def_p.has_default()) {
				def_p.set_default_value(fwd_p.default_value());
				if (fwd_p.has_default_value_position()) {
					def_p.set_default_value_position(fwd_p.default_value_position());
				}
			}
		}
	}

	// Returns true if 'name' (exact StringHandle) was registered as a class template.
	// Used in codegen to skip uninstantiated class template pattern structs in
	// getTypesByNameMap() without accidentally skipping non-template structs that share an
	// unqualified name with a template in a different namespace.
	bool isClassTemplate(StringHandle name) const {
		TemplateNameLookupRequest request;
		request.name = name;
		request.lookup_kind = TemplateNameLookupKind::Ordinary;
		request.timing = TemplateNameLookupTiming::PointOfDefinition;
		return lookupTemplateName(request).hasClassTemplate();
	}

	// Register a template using QualifiedIdentifier.
	// Stores under the unqualified name for backward-compatible lookups.
	// If the identifier has a non-global namespace, also stores under the
	// fully-qualified name (e.g. "std::vector") so that namespace-qualified
	// lookups work without manual dual registration by the caller.
	void registerTemplate(QualifiedIdentifier qi, ASTNode template_node) {
		forEachQualifiedName(qi, [&](std::string_view name) {
			registerTemplate(name, template_node);
		});
	}

	// Register template parameter names for a template
	void registerTemplateParameters(StringHandle key, const TemplateParamNameVector& param_names) {
		template_parameters_[key] = param_names;
	}

	// Register an alias template: template<typename T> using Ptr = T*;
	void register_alias_template(std::string_view name, ASTNode alias_node) {
		StringHandle key = StringTable::getOrInternStringHandle(name);
		alias_templates_[key] = alias_node;
	}

	void register_alias_template(StringHandle name, ASTNode alias_node) {
		alias_templates_[name] = alias_node;
	}

	// Register an alias template using QualifiedIdentifier.
	void register_alias_template(QualifiedIdentifier qi, ASTNode alias_node) {
		forEachQualifiedName(qi, [&](std::string_view name) {
			register_alias_template(name, alias_node);
		});
	}

	// Register a variable template: template<typename T> constexpr T pi = T(3.14159...);
	void registerVariableTemplate(std::string_view name, ASTNode variable_template_node) {
		StringHandle key = StringTable::getOrInternStringHandle(name);
		variable_templates_[key] = variable_template_node;
	}

	void registerVariableTemplate(StringHandle name, ASTNode variable_template_node) {
		variable_templates_[name] = variable_template_node;
	}

	// Register a variable template using QualifiedIdentifier.
	void registerVariableTemplate(QualifiedIdentifier qi, ASTNode variable_template_node) {
		forEachQualifiedName(qi, [&](std::string_view name) {
			registerVariableTemplate(name, variable_template_node);
		});
	}

	// Look up a variable template by name
	std::optional<ASTNode> lookupVariableTemplate(std::string_view name) const {
		return lookupVariableTemplate(StringTable::getOrInternStringHandle(name));
	}

	std::optional<ASTNode> lookupVariableTemplate(StringHandle name) const {
		TemplateNameLookupRequest request;
		request.name = name;
		request.lookup_kind = TemplateNameLookupKind::Ordinary;
		request.timing = TemplateNameLookupTiming::PointOfDefinition;
		return lookupTemplateName(request).firstDeclarationOfKind(TemplateDeclarationKind::VariableTemplate);
	}

	// Register a variable template partial specialization with its pattern args
	void registerVariableTemplateSpecialization(std::string_view base_name,
												std::span<const TemplateParameterNode> template_params,
												std::span<const TemplateTypeArg> pattern_args,
												ASTNode specialized_node) {
		StringHandle key = StringTable::getOrInternStringHandle(base_name);
		TemplateParameterVector typed_template_params;
		typed_template_params.reserve(template_params.size());
		for (const TemplateParameterNode& template_param : template_params) {
			typed_template_params.push_back(template_param);
		}
		std::optional<SfinaeCondition> sfinae_condition =
			inferSfinaeCondition(template_params, pattern_args);
		variable_template_specializations_[key].push_back(
			TemplatePattern{std::move(typed_template_params), pattern_args, specialized_node, std::move(sfinae_condition)});
	}
	// Find the best matching variable template partial specialization for concrete args.
	// Returns the specialized ASTNode and the deduced parameter substitutions.
	struct VarTemplateSpecMatch {
		ASTNode node;
		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>> substitutions;
	};

	std::optional<VarTemplateSpecMatch> findVariableTemplateSpecialization(
		std::string_view base_name,
		std::span<const TemplateTypeArg> concrete_args) const {
		StringHandle key = StringTable::getOrInternStringHandle(base_name);
		auto it = variable_template_specializations_.find(key);
		if (it == variable_template_specializations_.end()) {
			return std::nullopt;
		}

		const TemplatePattern* best_match = nullptr;
		int best_specificity = -1;
		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>> best_subs;

		for (const auto& pattern : it->second) {
			std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>> subs;
			if (pattern.matches(concrete_args, subs)) {
				int spec = pattern.specificity();
				if (spec > best_specificity) {
					best_specificity = spec;
					best_match = &pattern;
					best_subs = std::move(subs);
				}
			}
		}

		if (best_match) {
			return VarTemplateSpecMatch{best_match->specialized_node, std::move(best_subs)};
		}
		return std::nullopt;
	}

	// Look up an alias template by name
	std::optional<ASTNode> lookup_alias_template(std::string_view name) const {
		return lookup_alias_template(StringTable::getOrInternStringHandle(name));
	}

	std::optional<ASTNode> lookup_alias_template(StringHandle name) const {
		TemplateNameLookupRequest request;
		request.name = name;
		request.lookup_kind = TemplateNameLookupKind::Ordinary;
		request.timing = TemplateNameLookupTiming::PointOfDefinition;
		return lookupTemplateName(request).firstDeclarationOfKind(TemplateDeclarationKind::AliasTemplate);
	}

	// Get all alias template names with a given prefix (for template instantiation)
	// Used to copy member template aliases from primary template to instantiated template
	std::vector<std::string_view> get_alias_templates_with_prefix(std::string_view prefix) const {
		std::vector<std::string_view> result;
		for (const auto& [name_handle, node] : alias_templates_) {
			std::string_view name = StringTable::getStringView(name_handle);
			if (name.starts_with(prefix)) {
				result.push_back(name);
			}
		}
		return result;
	}

	// Register a deduction guide: template<typename T> ClassName(T) -> ClassName<T>;
	void register_deduction_guide(std::string_view class_name, ASTNode guide_node) {
		register_deduction_guide(StringTable::getOrInternStringHandle(class_name), guide_node);
	}

	void register_deduction_guide(StringHandle class_name, ASTNode guide_node) {
		deduction_guides_[class_name].push_back(guide_node);
	}

	// Look up deduction guides for a class template
	std::vector<ASTNode> lookup_deduction_guides(std::string_view class_name) const {
		return lookup_deduction_guides(StringTable::getOrInternStringHandle(class_name));
	}

	std::vector<ASTNode> lookup_deduction_guides(StringHandle class_name) const {
		auto it = deduction_guides_.find(class_name);
		if (it != deduction_guides_.end()) {
			return it->second;
		}
		return {};
	}

	// Get template parameter names for a template
	TemplateParamNameVector getTemplateParameters(StringHandle name) const {
		// Heterogeneous lookup - string_view accepted directly
		auto it = template_parameters_.find(name);
		if (it != template_parameters_.end()) {
			return it->second;
		}
		return {};
	}

	// Look up a template by name
	// If multiple overloads exist, returns the first one registered
	// For all overloads, use lookupAllTemplates()
	std::optional<ASTNode> lookupTemplate(std::string_view name) const {
		return lookupTemplate(StringTable::getOrInternStringHandle(name));
	}

	std::optional<ASTNode> lookupTemplate(StringHandle name) const {
		TemplateNameLookupRequest request;
		request.name = name;
		request.lookup_kind = TemplateNameLookupKind::Ordinary;
		request.timing = TemplateNameLookupTiming::PointOfDefinition;
		TemplateNameLookupResult lookup = lookupTemplateName(request);
		if (auto class_template = lookup.firstDeclarationOfKind(TemplateDeclarationKind::ClassTemplate);
			class_template.has_value()) {
			return class_template;
		}
		return lookup.firstDeclarationOfKind(TemplateDeclarationKind::FunctionTemplate);
	}

	// Look up a template using QualifiedIdentifier.
	// Tries the qualified name first, then falls back to unqualified.
	std::optional<ASTNode> lookupTemplate(QualifiedIdentifier qi) const {
		if (qi.hasNamespace()) {
			StringHandle qualified = gNamespaceRegistry.buildQualifiedIdentifier(
				qi.namespace_handle, qi.identifier_handle);
			TemplateNameLookupRequest request;
			request.name = qualified;
			request.lookup_kind = TemplateNameLookupKind::Qualified;
			request.timing = TemplateNameLookupTiming::PointOfDefinition;
			request.definition_namespace = qi.namespace_handle;
			TemplateNameLookupResult result = lookupTemplateName(request);
			if (auto class_template = result.firstDeclarationOfKind(TemplateDeclarationKind::ClassTemplate);
				class_template.has_value()) {
				return class_template;
			}
			if (auto function_template = result.firstDeclarationOfKind(TemplateDeclarationKind::FunctionTemplate);
				function_template.has_value()) {
				return function_template;
			}
		}
		return lookupTemplate(qi.identifier_handle);
	}

	const StructDeclarationNode* findClassTemplateInstantiationDeclaration(
		const StructDeclarationNode* family_declaration,
		std::span<const TemplateTypeArg> template_arguments) const {
		if (family_declaration == nullptr) {
			return nullptr;
		}
		auto structDeclaration =
			[](const ASTNode& node) -> const StructDeclarationNode* {
				if (node.is<TemplateClassDeclarationNode>()) {
					return &node.as<TemplateClassDeclarationNode>()
							.class_decl_node();
				}
				if (node.is<StructDeclarationNode>()) {
					return &node.as<StructDeclarationNode>();
				}
				return nullptr;
			};
		for (const auto& [registered_name, declarations] : templates_) {
			bool names_family = false;
			for (const ASTNode& declaration : declarations) {
				if (structDeclaration(declaration) == family_declaration) {
					names_family = true;
					break;
				}
			}
			if (!names_family) {
				continue;
			}
			const FlashCpp::TemplateInstantiationKey key =
				FlashCpp::makeInstantiationKey(
					registered_name,
					template_arguments);
			auto instantiation = instantiations_.find(key);
			if (instantiation != instantiations_.end()) {
				if (instantiation->second.node.has_value()) {
					return structDeclaration(instantiation->second.node);
				}
			}
		}
		return nullptr;
	}

	const StructDeclarationNode* findClassTemplateInstantiationDeclaration(
		TemplateDeclId family_template_decl_id,
		std::span<const TemplateTypeArg> template_arguments) const {
		if (!family_template_decl_id) {
			return nullptr;
		}
		auto structDeclaration =
			[](const ASTNode& node) -> const StructDeclarationNode* {
				if (node.is<TemplateClassDeclarationNode>()) {
					return &node.as<TemplateClassDeclarationNode>()
							 .class_decl_node();
				}
				if (node.is<StructDeclarationNode>()) {
					return &node.as<StructDeclarationNode>();
				}
				return nullptr;
		};
		for (const auto& [registered_name, declarations] : templates_) {
			const bool names_family = std::ranges::any_of(
				declarations,
				[&](const ASTNode& declaration) {
					const StructDeclarationNode* class_declaration =
						structDeclaration(declaration);
					return class_declaration != nullptr &&
						class_declaration->has_template_decl_id() &&
						class_declaration->template_decl_id() ==
							family_template_decl_id;
				});
			if (!names_family) {
				continue;
			}
			const FlashCpp::TemplateInstantiationKey key =
				FlashCpp::makeInstantiationKey(
					registered_name,
					template_arguments);
			auto instantiation = instantiations_.find(key);
			if (instantiation != instantiations_.end()) {
				if (instantiation->second.node.has_value()) {
					return structDeclaration(instantiation->second.node);
				}
			}
		}
		return nullptr;
	}

	bool isClassTemplatePatternInFamily(
		const StructDeclarationNode* pattern_declaration,
		TemplateDeclId family_template_decl_id) const {
		if (pattern_declaration == nullptr || !family_template_decl_id) {
			return false;
		}
		auto structDeclaration =
			[](const ASTNode& node) -> const StructDeclarationNode* {
				if (node.is<TemplateClassDeclarationNode>()) {
					return &node.as<TemplateClassDeclarationNode>()
							 .class_decl_node();
				}
				if (node.is<StructDeclarationNode>()) {
					return &node.as<StructDeclarationNode>();
				}
				return nullptr;
		};
		for (const auto& [registered_name, declarations] : templates_) {
			const bool contains_family = std::ranges::any_of(
				declarations,
				[&](const ASTNode& declaration) {
					const StructDeclarationNode* class_declaration =
						structDeclaration(declaration);
					return class_declaration != nullptr &&
						class_declaration->has_template_decl_id() &&
						class_declaration->template_decl_id() ==
							family_template_decl_id;
				});
			if (!contains_family) {
				continue;
			}
			auto patterns = specialization_patterns_.find(registered_name);
			if (patterns == specialization_patterns_.end()) {
				continue;
			}
			for (const TemplatePattern& pattern : patterns->second) {
				if (structDeclaration(pattern.specialized_node) == pattern_declaration) {
					return true;
				}
			}
		}
		return false;
	}

	bool isClassTemplateSpecializationPattern(
		const StructDeclarationNode* pattern_declaration) const {
		return pattern_declaration != nullptr &&
			class_template_specialization_patterns_.contains(pattern_declaration);
	}

	TemplateNameLookupResult lookupTemplateName(const TemplateNameLookupRequest& request) const {
		TemplateNameLookupResult result;
		result.request = request;
		StringHandle lookup_name = request.name;
		if (request.lookup_kind == TemplateNameLookupKind::Member &&
			request.owner_name.isValid() &&
			request.name.isValid()) {
			StringBuilder lookup_name_builder;
			lookup_name_builder.append(request.owner_name.view())
				.append("::")
				.append(request.name.view());
			lookup_name = StringTable::getOrInternStringHandle(lookup_name_builder);
		}
		result.resolved_name = lookup_name;
		result.used_definition_context =
			request.timing == TemplateNameLookupTiming::PointOfDefinition ||
			(!request.is_dependent && request.timing == TemplateNameLookupTiming::Immediate);
		result.used_point_of_instantiation_context =
			request.timing == TemplateNameLookupTiming::PointOfInstantiation ||
			(request.is_dependent && request.timing == TemplateNameLookupTiming::Immediate);

		auto appendCandidate = [&](TemplateDeclarationKind kind, const ASTNode& node, size_t ordinal) {
			TemplateNameLookupCandidate candidate;
			candidate.declaration = node;
			candidate.identity.kind = kind;
			candidate.identity.lookup_name = lookup_name;
			candidate.identity.declared_name = request.name;
			candidate.identity.declaration_address = node.raw_pointer();
			candidate.identity.overload_ordinal = ordinal;
			candidate.lookup_kind = request.lookup_kind;
			candidate.lookup_owner_name = request.owner_name;
			candidate.declaring_owner_name = request.owner_name;
			if (const FunctionDeclarationNode* function_decl = get_function_decl_node(node)) {
				candidate.identity.declared_name = function_decl->decl_node().identifier_token().handle();
				candidate.declaration_line = function_decl->decl_node().identifier_token().line();
				candidate.declaration_file_index = function_decl->decl_node().identifier_token().file_index();
			}
			result.candidates.push_back(candidate);
		};

		if (auto alias_it = alias_templates_.find(lookup_name);
			alias_it != alias_templates_.end()) {
			appendCandidate(TemplateDeclarationKind::AliasTemplate, alias_it->second, 0);
		}

		if (auto variable_it = variable_templates_.find(lookup_name);
			variable_it != variable_templates_.end()) {
			appendCandidate(TemplateDeclarationKind::VariableTemplate, variable_it->second, 0);
		}

		if (auto template_it = templates_.find(lookup_name);
			template_it != templates_.end()) {
			size_t ordinal = 0;
			for (const ASTNode& template_node : template_it->second) {
				TemplateDeclarationKind kind = TemplateDeclarationKind::FunctionTemplate;
				if (template_node.is<TemplateClassDeclarationNode>()) {
					kind = TemplateDeclarationKind::ClassTemplate;
				}
				appendCandidate(kind, template_node, ordinal);
				++ordinal;
			}
		}

		return result;
	}

	// Look up all template overloads for a given name
	const std::vector<ASTNode>* lookupAllTemplates(std::string_view name) const {
		return lookupAllTemplates(StringTable::getOrInternStringHandle(name));
	}

	const std::vector<ASTNode>* lookupAllTemplates(StringHandle name) const {
		auto it = templates_.find(name);
		if (it != templates_.end()) {
			return &it->second;
		}
		return nullptr;
	}

	// Get all registered template names (for smart re-instantiation)
	std::vector<std::string_view> getAllTemplateNames() const {
		std::vector<std::string_view> result;
		result.reserve(templates_.size());
		for (const auto& [name_handle, _] : templates_) {
			result.push_back(StringTable::getStringView(name_handle));
		}
		return result;
	}

	// Check if a template instantiation already exists
	bool hasInstantiation(const FlashCpp::TemplateInstantiationKey& key) const {
		if (!hasInstantiationEntry(key)) {
			return false;
		}
		TypeIndex ignored;
		return getInstantiation(key, ignored).has_value();
	}

	// Get an existing instantiation
	std::optional<ASTNode> getInstantiation(const FlashCpp::TemplateInstantiationKey& key) const {
		TypeIndex ignored;
		return getInstantiation(key, ignored);
	}

	std::optional<ASTNode> getInstantiation(const FlashCpp::TemplateInstantiationKey& key, TypeIndex& class_type) const {
		auto it = instantiations_.find(key);
		if (it != instantiations_.end()) {
			if (!it->second.node.has_value()) {
				class_type = {};
				return std::nullopt;
			}
			class_type = it->second.class_type;
			return it->second.node;
		}
		class_type = {};
		return std::nullopt;
	}

	size_t beginTransaction() {
		journal_marks_.push_back({instantiation_journal_.size(), outer_binding_journal_.size()});
		return journal_marks_.size();
	}
	void validateTransactionDepth(size_t depth) const {
		if (depth == 0 || journal_marks_.size() != depth) {
			throw InternalError("template registry: transactions must close in nesting order");
		}
	}
	void commitTransaction(size_t depth) {
		validateTransactionDepth(depth);
		journal_marks_.pop_back();
		if (journal_marks_.empty()) {
			instantiation_journal_.clear();
			outer_binding_journal_.clear();
		}
	}
	void rollbackTransaction(size_t depth) {
		validateTransactionDepth(depth);
		const JournalMark mark = journal_marks_.back();
		while (outer_binding_journal_.size() > mark.outer_bindings) {
			OuterBindingJournalEntry& entry = outer_binding_journal_.back();
			if (entry.had_previous) {
				outer_template_bindings_.insert_or_assign(entry.key, std::move(entry.previous));
			} else {
				outer_template_bindings_.erase(entry.key);
			}
			outer_binding_journal_.pop_back();
		}
		while (instantiation_journal_.size() > mark.instantiations) {
			InstantiationJournalEntry& entry = instantiation_journal_.back();
			if (entry.had_previous) {
				setInstantiationSlot(entry.key, entry.previous.node, entry.previous.class_type);
			} else {
				// Keep the key as an ignored tombstone instead of adding a new
				// instantiations_.erase site, which would grow the ratcheted
				// flat-template-storage inventory. Retention ends at clear().
				setInstantiationSlot(entry.key, ASTNode{}, TypeIndex{});
			}
			instantiation_journal_.pop_back();
		}
		journal_marks_.pop_back();
		if (journal_marks_.empty()) {
			instantiation_journal_.clear();
			outer_binding_journal_.clear();
		}
	}

	// Register a new instantiation
	void registerInstantiation(const FlashCpp::TemplateInstantiationKey& key, ASTNode instantiated_node) {
		journalInstantiationMutation(key);
		instantiations_[key] = {instantiated_node, {}};
	}

	void registerClassInstantiation(const FlashCpp::TemplateInstantiationKey& key, ASTNode node, TypeIndex class_type) {
		journalInstantiationMutation(key);
		setInstantiationSlot(key, node, class_type);
	}

	// Convenience method: lookup instantiation using template name and TemplateTypeArg args
	std::optional<ASTNode> getInstantiation(StringHandle template_name,
											std::span<const TemplateTypeArg> args) const {
		auto key = FlashCpp::makeInstantiationKey(template_name, args);
		return getInstantiation(key);
	}

	// -------- Per-overload SFINAE failure memo --------
	//
	// TemplateInstantiationKey hashes `template_name + args` across all overloads
	// of a given template function, so storing a FailedSubstitution node under it
	// would be returned as a cache hit for an unrelated overload.  This separate
	// set discriminates by a caller-supplied opaque "overload id" — in practice
	// the address of the overload's FunctionDeclarationNode, which is stable for
	// the lifetime of the compilation — so two overloads of the same template
	// name with identical arity and identical deduced args (the exact case that
	// a mere parameter-count discriminator fails to separate) are still memoised
	// independently.  Only SFINAE paths in try_instantiate_single_template touch
	// it; successful-instantiation lookup is unchanged.
	struct FailedInstantiationKey {
		FlashCpp::TemplateInstantiationKey base_key;
		uintptr_t overload_id = 0;

		bool operator==(const FailedInstantiationKey& other) const {
			return overload_id == other.overload_id && base_key == other.base_key;
		}
	};

	struct FailedInstantiationKeyHash {
		size_t operator()(const FailedInstantiationKey& k) const {
			size_t h = FlashCpp::TemplateInstantiationKeyHash{}(k.base_key);
			h ^= std::hash<uintptr_t>{}(k.overload_id) + 0x9e3779b9 + (h << 6) + (h >> 2);
			return h;
		}
	};

	void markFailedInstantiation(const FlashCpp::TemplateInstantiationKey& key,
								 uintptr_t overload_id) {
		failed_instantiations_.insert(FailedInstantiationKey{key, overload_id});
	}

	bool isFailedInstantiation(const FlashCpp::TemplateInstantiationKey& key,
							   uintptr_t overload_id) const {
		return failed_instantiations_.find(FailedInstantiationKey{key, overload_id}) !=
			   failed_instantiations_.end();
	}

	// Helper to convert TypeCategory to string for mangling
	static std::string_view typeToString(TypeCategory cat) {
		switch (cat) {
		case TypeCategory::Int:
			return "int";
		case TypeCategory::Float:
			return "float";
		case TypeCategory::Double:
			return "double";
		case TypeCategory::Bool:
			return "bool";
		case TypeCategory::Char:
			return "char";
		case TypeCategory::Long:
			return "long";
		case TypeCategory::LongLong:
			return "longlong";
		case TypeCategory::Short:
			return "short";
		case TypeCategory::UnsignedInt:
			return "uint";
		case TypeCategory::UnsignedLong:
			return "ulong";
		case TypeCategory::UnsignedLongLong:
			return "ulonglong";
		case TypeCategory::UnsignedShort:
			return "ushort";
		case TypeCategory::UnsignedChar:
			return "uchar";
		default:
			return "?";
		}
	}

	// Helper to convert string to TypeCategory for parsing mangled names
	static TypeCategory stringToType(std::string_view str) {
		if (str == "int")
			return TypeCategory::Int;
		if (str == "float")
			return TypeCategory::Float;
		if (str == "double")
			return TypeCategory::Double;
		if (str == "bool")
			return TypeCategory::Bool;
		if (str == "char")
			return TypeCategory::Char;
		if (str == "long")
			return TypeCategory::Long;
		if (str == "longlong")
			return TypeCategory::LongLong;
		if (str == "short")
			return TypeCategory::Short;
		if (str == "uint")
			return TypeCategory::UnsignedInt;
		if (str == "ulong")
			return TypeCategory::UnsignedLong;
		if (str == "ulonglong")
			return TypeCategory::UnsignedLongLong;
		if (str == "ushort")
			return TypeCategory::UnsignedShort;
		if (str == "uchar")
			return TypeCategory::UnsignedChar;
		return TypeCategory::Invalid;
	}

	// Generate a mangled name for a template instantiation using hash-based naming
	// Example: max<int> -> max$a1b2c3d4, max<int, 5> -> max$e5f6g7h8
	// Build a unique hash-based name for a template instantiation and register it.
	// This avoids collisions from underscore-based naming (e.g., type names with underscores)
	std::string_view mangleTemplateName(std::string_view base_name, std::span<const TemplateTypeArg> args) {
		auto result = FlashCpp::generateInstantiatedNameFromArgs(base_name, args);
		return result;
	}

	// Register an out-of-line template member function definition (StringHandle overload)
	void registerOutOfLineMember(StringHandle class_name, OutOfLineMemberFunction member_func) {
		out_of_line_members_[class_name].push_back(std::move(member_func));
	}

	// Register an out-of-line template member function definition (string_view overload)
	void registerOutOfLineMember(std::string_view class_name, OutOfLineMemberFunction member_func) {
		StringHandle key = StringTable::getOrInternStringHandle(class_name);
		registerOutOfLineMember(key, std::move(member_func));
	}

	// Register an out-of-line template member function definition using QualifiedIdentifier.
	void registerOutOfLineMember(const QualifiedIdentifier& qi, const OutOfLineMemberFunction& member_func) {
		forEachQualifiedName(qi, [&](std::string_view name) {
			registerOutOfLineMember(name, member_func);
		});
	}

	// Get out-of-line member functions for a class (StringHandle overload)
	std::vector<OutOfLineMemberFunction> getOutOfLineMemberFunctions(StringHandle class_name) const {
		auto it = out_of_line_members_.find(class_name);
		if (it != out_of_line_members_.end()) {
			return it->second;
		}
		return {};
	}

	// Get out-of-line member functions for a class (string_view overload)
	std::vector<OutOfLineMemberFunction> getOutOfLineMemberFunctions(std::string_view class_name) const {
		// Heterogeneous lookup - string_view accepted directly
		auto it = out_of_line_members_.find(class_name);
		if (it != out_of_line_members_.end()) {
			return it->second;
		}
		return {};
	}

	// Register an out-of-line template static member variable definition (StringHandle overload)
	void registerOutOfLineMemberVariable(StringHandle class_name, OutOfLineMemberVariable member_var) {
		out_of_line_variables_[class_name].push_back(std::move(member_var));
	}

	// Register an out-of-line template static member variable definition (string_view overload)
	void registerOutOfLineMemberVariable(std::string_view class_name, OutOfLineMemberVariable member_var) {
		StringHandle key = StringTable::getOrInternStringHandle(class_name);
		registerOutOfLineMemberVariable(key, std::move(member_var));
	}

	// Register an out-of-line template static member variable definition using QualifiedIdentifier.
	void registerOutOfLineMemberVariable(const QualifiedIdentifier& qi, const OutOfLineMemberVariable& member_var) {
		forEachQualifiedName(qi, [&](std::string_view name) {
			registerOutOfLineMemberVariable(name, member_var);
		});
	}

	// Get out-of-line member variables for a class (StringHandle overload)
	std::vector<OutOfLineMemberVariable> getOutOfLineMemberVariables(StringHandle class_name) const {
		auto it = out_of_line_variables_.find(class_name);
		if (it != out_of_line_variables_.end()) {
			return it->second;
		}
		return {};
	}

	// Get out-of-line member variables for a class (string_view overload)
	std::vector<OutOfLineMemberVariable> getOutOfLineMemberVariables(std::string_view class_name) const {
		// Heterogeneous lookup - string_view accepted directly
		auto it = out_of_line_variables_.find(class_name);
		if (it != out_of_line_variables_.end()) {
			return it->second;
		}
		return {};
	}

	// Register an out-of-line template nested class definition (StringHandle overload)
	void registerOutOfLineNestedClass(StringHandle class_name, OutOfLineNestedClass nested_class) {
		out_of_line_nested_classes_[class_name].push_back(std::move(nested_class));
	}

	// Register an out-of-line template nested class definition (string_view overload)
	void registerOutOfLineNestedClass(std::string_view class_name, OutOfLineNestedClass nested_class) {
		StringHandle key = StringTable::getOrInternStringHandle(class_name);
		registerOutOfLineNestedClass(key, std::move(nested_class));
	}

	// Register an out-of-line template nested class definition using QualifiedIdentifier.
	void registerOutOfLineNestedClass(const QualifiedIdentifier& qi, const OutOfLineNestedClass& nested_class) {
		forEachQualifiedName(qi, [&](std::string_view name) {
			registerOutOfLineNestedClass(name, nested_class);
		});
	}

	// Get out-of-line nested classes for a class (StringHandle overload)
	std::vector<OutOfLineNestedClass> getOutOfLineNestedClasses(StringHandle class_name) const {
		auto it = out_of_line_nested_classes_.find(class_name);
		if (it != out_of_line_nested_classes_.end()) {
			return it->second;
		}
		return {};
	}

	// Get out-of-line nested classes for a class (string_view overload)
	std::vector<OutOfLineNestedClass> getOutOfLineNestedClasses(std::string_view class_name) const {
		auto it = out_of_line_nested_classes_.find(class_name);
		if (it != out_of_line_nested_classes_.end()) {
			return it->second;
		}
		return {};
	}

	// Register outer template parameter bindings for a member function template
	// of an instantiated class template (e.g., Container<int>::convert has T→int)
	void registerOuterTemplateBinding(std::string_view qualified_name, OuterTemplateBinding binding) {
		registerOuterTemplateBinding(StringTable::getOrInternStringHandle(qualified_name), std::move(binding));
	}

	void registerOuterTemplateBinding(StringHandle qualified_name, OuterTemplateBinding binding) {
		if (!journal_marks_.empty()) {
			outer_binding_journal_.emplace_back();
			OuterBindingJournalEntry& entry = outer_binding_journal_.back();
			entry.key = qualified_name;
			if (auto existing = outer_template_bindings_.find(qualified_name); existing != outer_template_bindings_.end()) {
				entry.had_previous = true;
				entry.previous = existing->second;
			}
		}
		outer_template_bindings_[qualified_name] = std::move(binding);
	}

	// Get outer template parameter bindings for a member function template
	const OuterTemplateBinding* getOuterTemplateBinding(std::string_view qualified_name) const {
		return getOuterTemplateBinding(StringTable::getOrInternStringHandle(qualified_name));
	}

	const OuterTemplateBinding* getOuterTemplateBinding(StringHandle qualified_name) const {
		auto it = outer_template_bindings_.find(qualified_name);
		if (it != outer_template_bindings_.end()) {
			return &it->second;
		}
		return nullptr;
	}

	// Register a template specialization pattern using QualifiedIdentifier.
	void registerSpecializationPattern(QualifiedIdentifier qi,
									   std::span<const TemplateParameterNode> template_params,
									   std::span<const TemplateTypeArg> pattern_args,
									   ASTNode specialized_node,
									   std::optional<SfinaeCondition> sfinae_cond, std::optional<ASTNode> requires_clause) {
		forEachQualifiedName(qi, [&](std::string_view name) {
			registerSpecializationPatternByName(
				StringTable::getOrInternStringHandle(name),
				template_params,
				pattern_args,
				specialized_node,
				sfinae_cond, requires_clause);
		});
	}

	// Register a template specialization using QualifiedIdentifier.
	void registerSpecialization(QualifiedIdentifier qi, std::span<const TemplateTypeArg> template_args, ASTNode specialized_node) {
		forEachQualifiedName(qi, [&](std::string_view name) {
			registerSpecializationByName(name, template_args, specialized_node);
		});
	}

	// Look up an exact template specialization (no pattern matching)
	std::optional<ASTNode> lookupExactSpecialization(std::string_view template_name, std::span<const TemplateTypeArg> template_args) const {
		SpecializationKey key{StringTable::getOrInternStringHandle(template_name), canonicalizeTemplateArgsForExactSpecialization(template_args)};

		FLASH_LOG(Templates, Trace, "lookupExactSpecialization: '", template_name, "' with ", template_args.size(), " args");
		if (FLASH_LOG_ENABLED(Templates, Debug)) {
			for (size_t i = 0; i < key.template_args.size(); ++i) {
				const auto& arg = key.template_args[i];
				FLASH_LOG(Templates, Trace, "  lookup_arg[", i, "] value=", arg.value, ", cat=", static_cast<int>(arg.category()),
						  ", is_value=", arg.is_value, ", is_dependent=", arg.is_dependent);
			}
		}

		auto it = specializations_.find(key);
		if (it != specializations_.end()) {
			return it->second;
		}

		// A cv-qualified type argument can reach a trait-like template through a
		// dependent default before its cv-preserving helper is considered.  If the
		// template has an exact specialization for the same unqualified type, use
		// that specialization as the canonical match.  Keep references, pointers,
		// arrays, and value arguments structural; only top-level type cv is removed.
		TemplateArgumentVector unqualified_args = key.template_args;
		bool removed_top_level_cv = false;
		for (TemplateTypeArg& arg : unqualified_args) {
			if (!arg.is_value &&
				arg.pointer_depth == 0 &&
				arg.ref_qualifier == ReferenceQualifier::None &&
				!arg.is_array &&
				arg.cv_qualifier != CVQualifier::None) {
				arg.cv_qualifier = CVQualifier::None;
				removed_top_level_cv = true;
			}
		}
		if (removed_top_level_cv) {
			SpecializationKey unqualified_key{
				StringTable::getOrInternStringHandle(template_name),
				std::move(unqualified_args)};
			auto unqualified_it = specializations_.find(unqualified_key);
			if (unqualified_it != specializations_.end()) {
				return unqualified_it->second;
			}
		}

		return std::nullopt;
	}

	// Look up a template specialization (exact match first, then pattern match)
	std::optional<ASTNode> lookupSpecialization(std::string_view template_name, std::span<const TemplateTypeArg> template_args, Parser& parser) const {
		FLASH_LOG(Templates, Trace, "lookupSpecialization: template_name='", template_name, "', num_args=", template_args.size());

		// First, try exact match
		auto exact = lookupExactSpecialization(template_name, template_args);
		if (exact.has_value()) {
			FLASH_LOG(Templates, Trace, "  Found exact specialization match");
			return exact;
		}

		// No exact match - try pattern matching
		FLASH_LOG(Templates, Trace, "  No exact match, trying pattern matching...");
		auto pattern_result = matchSpecializationPattern(template_name, template_args, parser);
		if (pattern_result.has_value()) {
			FLASH_LOG(Templates, Debug, "  Found pattern match!");
		} else {
			FLASH_LOG(Templates, Trace, "  No pattern match found");
		}
		return pattern_result;
	}

	// Look up a template specialization using QualifiedIdentifier.
	// Tries qualified name first, then falls back to unqualified.
	std::optional<ASTNode> lookupSpecialization(QualifiedIdentifier qi, std::span<const TemplateTypeArg> template_args, Parser& parser) const {
		if (qi.hasNamespace()) {
			StringHandle qualified = gNamespaceRegistry.buildQualifiedIdentifier(
				qi.namespace_handle, qi.identifier_handle);
			auto result = lookupSpecialization(StringTable::getStringView(qualified), template_args, parser);
			if (result.has_value())
				return result;
		}
		return lookupSpecialization(StringTable::getStringView(qi.identifier_handle), template_args, parser);
	}

	bool hasExactSpecializationsForName(std::string_view template_name) const {
		StringHandle name_handle = StringTable::getOrInternStringHandle(template_name);
		for (const auto& entry : specializations_) {
			if (entry.first.template_name == name_handle) {
				return true;
			}
		}
		return false;
	}

	// Find a matching specialization pattern (StringHandle overload)
	std::optional<ASTNode> matchSpecializationPattern(StringHandle template_name, std::span<const TemplateTypeArg> concrete_args, Parser& parser) const {
		return matchSpecializationPattern(StringTable::getStringView(template_name), concrete_args, parser);
	}

	// Find a matching specialization pattern (string_view overload)
	std::optional<ASTNode> matchSpecializationPattern(std::string_view template_name, std::span<const TemplateTypeArg> concrete_args, Parser& parser) const {
		auto match = matchSpecializationPatternWithBindings(template_name, concrete_args, parser);
		return match.has_value()
			? std::optional<ASTNode>(match->node)
			: std::nullopt;
	}

	std::optional<SpecializationPatternMatch> matchSpecializationPatternWithBindings(
		std::string_view template_name, std::span<const TemplateTypeArg> concrete_args, Parser& parser) const {
		bool ambiguous = false;
		auto match = selectSpecializationPattern(template_name, concrete_args, parser, ambiguous);
		if (ambiguous) {
			throwAmbiguousClassTemplatePartialSpecialization(parser, template_name);
		}
		return match;
	}

	bool hasAmbiguousCallablePartialSpecialization(std::string_view template_name, std::span<const TemplateTypeArg> arguments, Parser& parser) const {
		if (arguments.size() != 1 || !arguments.front().hasFunctionSignature() || templateArgIsStructurallyDependent(arguments.front())) {
			return false;
		}
		const auto patterns = specialization_patterns_.find(template_name);
		if (patterns == specialization_patterns_.end() || patterns->second.size() < 2 || lookupExactSpecialization(template_name, arguments).has_value()) {
			return false;
		}
		bool ambiguous = false;
		(void)selectSpecializationPattern(template_name, arguments, parser, ambiguous);
		return ambiguous;
	}

private:
	std::optional<SpecializationPatternMatch> selectSpecializationPattern(
		std::string_view template_name, std::span<const TemplateTypeArg> concrete_args, Parser& parser, bool& ambiguous) const {
		// Heterogeneous lookup - string_view accepted directly
		auto patterns_it = specialization_patterns_.find(template_name);
		if (patterns_it == specialization_patterns_.end()) {
			FLASH_LOG(Templates, Trace, "    No patterns registered for template '", template_name, "'");
			return std::nullopt;	 // No patterns for this template
		}

		std::span<const TemplatePattern> patterns = patterns_it->second;
		FLASH_LOG(Templates, Trace, "    Found ", patterns.size(), " pattern(s) for template '", template_name, "'");

		const TemplatePattern* best_match = nullptr;
		std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>> best_substitutions;
		int best_specificity = -1;
		std::vector<TemplateBinding> best_bindings;
		// The migration and callable-ordering fixtures usually leave one or two viable patterns.
		TemplateVector<const TemplatePattern*, 2> callable_matches;
		const bool is_single_callable_argument = concrete_args.size() == 1 && concrete_args.front().hasFunctionSignature();

		// Find the most specific matching pattern
		for (size_t i = 0; i < patterns.size(); ++i) {
			const auto& pattern = patterns[i];
			FLASH_LOG(Templates, Trace, "    Checking pattern #", i, " (specificity=", pattern.specificity(), ")");
			std::unordered_map<StringHandle, TemplateTypeArg, StringHandleHash, std::equal_to<>> substitutions;
			std::vector<TemplateBinding> bindings;
			if (pattern.matches(concrete_args, substitutions, bindings)) {
				const bool has_constraints = pattern.requires_clause.has_value() || std::ranges::any_of(pattern.template_params,
					[](const TemplateParameterNode& parameter) { return parameter.has_concept_constraint(); });
				if (has_constraints && !specializationPatternConstraintsSatisfied(pattern, bindings, parser)) {
					continue;
				}
				FLASH_LOG(Templates, Trace, "      Pattern #", i, " MATCHES!");
				if (is_single_callable_argument && pattern.callableSignatureForPackOrdering() != nullptr) {
					callable_matches.push_back(&pattern);
				}
				const int spec = pattern.specificity();
				using Ordering = TemplatePattern::CallablePackOrdering;
				const Ordering ordering = best_match != nullptr ? pattern.compareCallablePackOrdering(*best_match) : Ordering::Unsupported;
				if (ordering == Ordering::MoreSpecialized ||
					((ordering == Ordering::Unsupported || ordering == Ordering::Equivalent) && spec > best_specificity)) {
					best_match = &pattern;
					best_substitutions = std::move(substitutions);
					best_bindings = std::move(bindings);
					best_specificity = spec;
					FLASH_LOG(Templates, Trace, "      New best match (specificity=", spec, ")");
				}
			} else {
				FLASH_LOG(Templates, Trace, "      Pattern #", i, " does not match");
			}
		}

		if (best_match) {
			// [temp.spec.partial.match] requires a winner over every other
			// match. An incomparable pair can both lose to a later partial.
			for (const TemplatePattern* candidate : callable_matches) {
				if (candidate != best_match && best_match->compareCallablePackOrdering(*candidate) == TemplatePattern::CallablePackOrdering::Incomparable) {
					ambiguous = true;
					return std::nullopt;
				}
			}
			FLASH_LOG(Templates, Debug, "    Selected best pattern (specificity=", best_specificity, ")");
			return SpecializationPatternMatch{
				best_match,
				best_match->specialized_node,
				std::move(best_substitutions),
				std::move(best_bindings)};
		}

		FLASH_LOG(Templates, Trace, "    No matching pattern found");
		return std::nullopt;
	}

public:
	// Clear all templates and instantiations
	void clear() {
		if (!journal_marks_.empty()) {
			throw InternalError("template registry: clear is not allowed while a transaction is open");
		}
		templates_.clear();
		template_parameters_.clear();
		instantiations_.clear();
		failed_instantiations_.clear();
		out_of_line_variables_.clear();
		out_of_line_members_.clear();
		out_of_line_nested_classes_.clear();
		specializations_.clear();
		specialization_patterns_.clear();
		class_template_specialization_patterns_.clear();
		alias_templates_.clear();
		variable_templates_.clear();
		variable_template_specializations_.clear();
		deduction_guides_.clear();
		instantiation_to_pattern_.clear();
		class_template_names_.clear();
		pattern_struct_names_.clear();
		pattern_to_base_name_.clear();
		partial_pattern_type_infos_.clear();
		pattern_identity_ordinal.store(0, std::memory_order_relaxed);
		constrained_pattern_counter.store(0, std::memory_order_relaxed);
		outer_template_bindings_.clear();
	}

	// Public access to specialization patterns for pattern matching in Parser
	std::unordered_map<StringHandle, std::vector<TemplatePattern>, TransparentStringHash, TransparentStringEqual> specialization_patterns_;
	std::unordered_set<const StructDeclarationNode*> class_template_specialization_patterns_;

	// Register a pattern struct name (for partial specializations) along with its base template name.
	// The base_template_name is stored for non-string-based reverse lookup (pattern → base template).
	void registerPatternStructName(StringHandle pattern_name, StringHandle base_template_name) {
		pattern_struct_names_.insert(pattern_name);
		pattern_to_base_name_[pattern_name] = base_template_name;
	}

	// Returns true if 'name' was registered as a pattern struct name
	bool isPatternStructName(StringHandle name) const {
		return pattern_struct_names_.count(name) > 0;
	}

	// Allocates a translation-unit-unique suffix for a synthesized partial-
	// specialization pattern name. Two partials can share all argument modifiers,
	// so spelling alone is not a type-record identity. Pattern identity is the
	// published environment: the suffix only keeps the legacy name-keyed fallback
	// and registry spellings distinct for shapes without a canonical environment.
	size_t nextPatternIdentityOrdinal() {
		return pattern_identity_ordinal.fetch_add(1, std::memory_order_relaxed);
	}

	// Associates a partial-pattern type record with its canonical environment.
	// The environment includes the declaration's pack and constraint identity, so
	// it is unique even when normalized argument patterns are identical.
	void registerPartialPatternTypeInfo(TemplateDeclId environment, TypeInfo& type_info) {
		if (!environment) {
			return;
		}
		partial_pattern_type_infos_[environment.value] = &type_info;
	}

	const StructTypeInfo* tryGetPartialPatternStructInfo(TemplateDeclId environment) const {
		if (!environment) {
			return nullptr;
		}
		auto it = partial_pattern_type_infos_.find(environment.value);
		if (it == partial_pattern_type_infos_.end() || it->second == nullptr) {
			return nullptr;
		}
		return it->second->getStructInfo();
	}

	// Look up the base template name for a pattern struct (non-string-based).
	// Returns the base template name (e.g., "Container" for "Container$pattern_TP"),
	// or std::nullopt if not found.
	std::optional<StringHandle> getPatternBaseTemplateName(StringHandle pattern_name) const {
		auto it = pattern_to_base_name_.find(pattern_name);
		if (it != pattern_to_base_name_.end()) {
			return it->second;
		}
		return std::nullopt;
	}

	// Register mapping from instantiated name to pattern name (for partial specializations)
	void register_instantiation_pattern(StringHandle instantiated_name, StringHandle pattern_name, StringHandle base_template_name) {
		instantiation_to_pattern_[instantiated_name] = pattern_name;
		registerPatternStructName(pattern_name, base_template_name);
	}

	// Look up which pattern was used for an instantiation
	std::optional<StringHandle> get_instantiation_pattern(StringHandle instantiated_name) const {
		auto it = instantiation_to_pattern_.find(instantiated_name);
		if (it != instantiation_to_pattern_.end()) {
			return it->second;
		}
		return std::nullopt;
	}

private:
	static std::optional<SfinaeCondition> inferSfinaeCondition(
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> pattern_args) {
		// A dependent type-alias partial specialization whose result is void has
		// the probe in its second argument after alias-template normalization.
		// The probe metadata comes from parsing and is independent of any library
		// spelling.
		if (pattern_args.size() != 2) {
			return std::nullopt;
		}
		const TemplateTypeArg& probe_arg = pattern_args[1];
		if (probe_arg.is_dependent ||
			probe_arg.category() != TypeCategory::Void ||
			!probe_arg.dependent_name.isValid()) {
			return std::nullopt;
		}

		const std::string_view dependent_name =
			StringTable::getStringView(probe_arg.dependent_name);
		const size_t first_scope = dependent_name.find("::");
		if (first_scope == std::string_view::npos || first_scope == 0 ||
			first_scope + 2 >= dependent_name.size()) {
			return std::nullopt;
		}

		const StringHandle parameter_name =
			StringTable::getOrInternStringHandle(
				dependent_name.substr(0, first_scope));
		for (size_t parameter_index = 0;
			 parameter_index < template_params.size();
			 ++parameter_index) {
			if (template_params[parameter_index].nameHandle() != parameter_name) {
				continue;
			}

			TemplateParamNameVector member_chain;
			std::string_view remaining = dependent_name.substr(first_scope + 2);
			while (!remaining.empty()) {
				const size_t next_scope = remaining.find("::");
				const std::string_view member_name =
					next_scope == std::string_view::npos
						? remaining
						: remaining.substr(0, next_scope);
				if (member_name.empty()) {
					return std::nullopt;
				}
				member_chain.push_back(
					StringTable::getOrInternStringHandle(member_name));
				if (next_scope == std::string_view::npos) {
					break;
				}
				remaining = remaining.substr(next_scope + 2);
			}
			if (!member_chain.empty()) {
				return SfinaeCondition(parameter_index, std::move(member_chain));
			}
			return std::nullopt;
		}
		return std::nullopt;
	}

	// Register a template specialization pattern under an already-normalized registry key.
	void registerSpecializationPatternByName(StringHandle template_name,
											 const TemplateParameterVector& template_params,
											 std::span<const TemplateTypeArg> pattern_args,
											 ASTNode specialized_node,
											 std::optional<SfinaeCondition> sfinae_cond, std::optional<ASTNode> requires_clause) {

		if (FLASH_LOG_ENABLED(Templates, Debug)) {
			FLASH_LOG(Templates, Debug, "registerSpecializationPattern: template_name='", StringTable::getStringView(template_name),
					  "', num_template_params=", template_params.size(), ", num_pattern_args=", pattern_args.size());

			// Debug: log each pattern arg
			for (size_t i = 0; i < pattern_args.size(); ++i) {
				const auto& arg = pattern_args[i];
				std::string_view dep_name_view = arg.dependent_name.isValid() ? StringTable::getStringView(arg.dependent_name) : "";
				FLASH_LOG(Templates, Trace, "  pattern_arg[", i, "]: base_type=", static_cast<int>(arg.category()),
						  ", type_index=", arg.type_index, ", is_dependent=", arg.is_dependent,
						  ", is_value=", arg.is_value, ", dependent_name='", dep_name_view, "'");
			}

			// Debug: log each template param type
			for (size_t i = 0; i < template_params.size(); ++i) {
				FLASH_LOG(Templates, Trace, "  template_param[", i, "]: name=", template_params[i].name());
			}
		}

		TemplatePattern pattern;
		pattern.template_params = template_params;
		pattern.pattern_args = pattern_args;
		pattern.specialized_node = specialized_node;
		pattern.sfinae_condition = sfinae_cond;
		pattern.requires_clause = requires_clause;

		if (!pattern.sfinae_condition.has_value()) {
			pattern.sfinae_condition = inferSfinaeCondition(template_params, pattern_args);
		}

		specialization_patterns_[template_name].push_back(std::move(pattern));
		const auto& stored_pattern = specialization_patterns_[template_name].back();
		if (stored_pattern.specialized_node.is<TemplateClassDeclarationNode>()) {
			class_template_specialization_patterns_.insert(
				&stored_pattern.specialized_node
					 .as<TemplateClassDeclarationNode>()
					 .class_decl_node());
		} else if (stored_pattern.specialized_node.is<StructDeclarationNode>()) {
			class_template_specialization_patterns_.insert(
				&stored_pattern.specialized_node.as<StructDeclarationNode>());
		}
		FLASH_LOG(Templates, Trace, "  Total patterns for '", StringTable::getStringView(template_name), "': ", specialization_patterns_[template_name].size());
		if (stored_pattern.sfinae_condition.has_value()) {
			StringBuilder member_chain_builder;
			bool first_member = true;
			for (StringHandle member_name : stored_pattern.sfinae_condition->member_chain) {
				if (!first_member) {
					member_chain_builder.append("::");
				}
				first_member = false;
				member_chain_builder.append(member_name);
			}
			std::string_view member_chain_view = member_chain_builder.commit();
			FLASH_LOG(Templates, Trace, "  SFINAE condition set: check param[", stored_pattern.sfinae_condition->template_param_index,
					  "]::", member_chain_view);
		}
	}

	void registerSpecializationPatternByName(StringHandle template_name,
											 std::span<const TemplateParameterNode> template_params,
											 std::span<const TemplateTypeArg> pattern_args,
											 ASTNode specialized_node,
											 std::optional<SfinaeCondition> sfinae_cond, std::optional<ASTNode> requires_clause) {
		TemplateParameterVector typed_template_params;
		typed_template_params.reserve(template_params.size());
		for (const TemplateParameterNode& template_param : template_params) {
			typed_template_params.push_back(template_param);
		}
		registerSpecializationPatternByName(template_name, typed_template_params, pattern_args, specialized_node, sfinae_cond, requires_clause);
	}

	// Register a template specialization under an already-normalized registry key.
	void registerSpecializationByName(std::string_view template_name, std::span<const TemplateTypeArg> template_args, ASTNode specialized_node) {
		SpecializationKey key{StringTable::getOrInternStringHandle(template_name), canonicalizeTemplateArgsForExactSpecialization(template_args)};
		specializations_[key] = specialized_node;
		FLASH_LOG(Templates, Debug, "registerSpecialization: '", template_name, "' with ", template_args.size(), " args");
		if (FLASH_LOG_ENABLED(Templates, Debug)) {
			for (size_t i = 0; i < key.template_args.size(); ++i) {
				const auto& arg = key.template_args[i];
				FLASH_LOG(Templates, Trace, "  spec_arg[", i, "] value=", arg.value, ", cat=", static_cast<int>(arg.category()),
						  ", is_value=", arg.is_value, ", is_dependent=", arg.is_dependent);
			}
		}
	}

	// Canonicalize exact-specialization keys so alias-shaped arguments (for example
	// a typedef that resolves to `int`) hit the same specialization entry as the
	// underlying concrete type. Exact specializations are keyed structurally, not by
	// the incidental alias TypeIndex/category that happened to reach registration or
	// lookup.
	static TemplateArgumentVector canonicalizeTemplateArgsForExactSpecialization(
		std::span<const TemplateTypeArg> template_args) {
		TemplateArgumentVector canonical_args;
		canonical_args.reserve(template_args.size());
		for (const TemplateTypeArg& arg : template_args) {
			TemplateTypeArg canonical_arg = arg;
			if (canonical_arg.type_index.is_valid()) {
				const ResolvedAliasTypeInfo alias_info = resolveAliasTypeInfo(canonical_arg.type_index);
				if (alias_info.type_index.is_valid()) {
					const TypeCategory resolved_category = alias_info.typeEnum();
					const TypeCategory canonical_category =
						resolved_category != TypeCategory::Invalid
							? resolved_category
							: canonical_arg.category();
					canonical_arg.type_index = alias_info.type_index.withCategory(canonical_category);
					if (!canonical_arg.hasFunctionSignature() && alias_info.function_signature.has_value()) {
						canonical_arg.setFunctionSignature(*alias_info.function_signature);
					}
				}
				if (canonical_arg.category() == TypeCategory::Invalid) {
					if (const TypeInfo* type_info = tryGetTypeInfo(canonical_arg.type_index)) {
						canonical_arg.type_index = canonical_arg.type_index.withCategory(type_info->typeEnum());
					}
				}
			}
			canonical_args.push_back(std::move(canonical_arg));
		}
		return canonical_args;
	}

	// Helper: Given a QualifiedIdentifier, call `fn` with both the unqualified name
	// and (if the identifier has a non-global namespace) the fully-qualified name.
	// Used by all QualifiedIdentifier registration overloads to eliminate duplication.
	template <typename Fn>
	void forEachQualifiedName(QualifiedIdentifier qi, Fn&& fn) {
		std::string_view simple = StringTable::getStringView(qi.identifier_handle);
		fn(simple);
		if (qi.hasNamespace()) {
			StringHandle qualified = gNamespaceRegistry.buildQualifiedIdentifier(
				qi.namespace_handle, qi.identifier_handle);
			std::string_view qualified_name = StringTable::getStringView(qualified);
			if (qualified_name != simple) {
				fn(qualified_name);
			}
		}
	}

	// Map from template name to template declaration nodes (StringHandle key for fast lookup)
	std::unordered_map<StringHandle, std::vector<ASTNode>, StringHandleHash, std::equal_to<>> templates_;

	// Map from template name to template parameter names (StringHandle key for fast lookup)
	std::unordered_map<StringHandle, TemplateParamNameVector, StringHandleHash, std::equal_to<>> template_parameters_;

	// Map from alias template name to TemplateAliasNode (StringHandle key for fast lookup)
	std::unordered_map<StringHandle, ASTNode, StringHandleHash, std::equal_to<>> alias_templates_;

	// Map from variable template name to TemplateVariableDeclarationNode (StringHandle key for fast lookup)
	std::unordered_map<StringHandle, ASTNode, StringHandleHash, std::equal_to<>> variable_templates_;

	// Map from variable template base name to partial specialization patterns (structural matching)
	std::unordered_map<StringHandle, std::vector<TemplatePattern>, StringHandleHash, std::equal_to<>> variable_template_specializations_;

	// Map from class template name to deduction guides (StringHandle key for fast lookup)
	std::unordered_map<StringHandle, std::vector<ASTNode>, StringHandleHash, std::equal_to<>> deduction_guides_;

	// TypeIndex-based template instantiation cache
	// Uses TemplateInstantiationKey for O(1) lookup without string concatenation
	std::unordered_map<FlashCpp::TemplateInstantiationKey, CachedInstantiation, FlashCpp::TemplateInstantiationKeyHash> instantiations_;

	// Per-overload SFINAE substitution-failure memo.  See markFailedInstantiation.
	std::unordered_set<FailedInstantiationKey, FailedInstantiationKeyHash> failed_instantiations_;

	// Map from class name to out-of-line member function definitions (StringHandle key for efficient lookup)
	std::unordered_map<StringHandle, std::vector<OutOfLineMemberFunction>, TransparentStringHash, TransparentStringEqual> out_of_line_members_;

	// Map from class name to out-of-line static member variable definitions (StringHandle key for efficient lookup)
	std::unordered_map<StringHandle, std::vector<OutOfLineMemberVariable>, TransparentStringHash, TransparentStringEqual> out_of_line_variables_;

	// Map from class name to out-of-line nested class definitions (StringHandle key for efficient lookup)
	std::unordered_map<StringHandle, std::vector<OutOfLineNestedClass>, TransparentStringHash, TransparentStringEqual> out_of_line_nested_classes_;

	// Map from qualified member function template name (e.g., "Container$hash::convert") to
	// outer template parameter bindings (e.g., T→int). Used during nested template instantiation.
	OuterTemplateBindingMap outer_template_bindings_;

	// Map from (template_name, template_args) to specialized class node (exact matches)
	std::unordered_map<SpecializationKey, ASTNode, SpecializationKeyHash> specializations_;

	// Map from instantiated struct name to the pattern struct name used (for partial specializations)
	// Example: "Wrapper_int_0" -> "Wrapper$pattern_TP_I0"
	// This allows looking up member aliases from the correct specialization
	std::unordered_map<StringHandle, StringHandle, StringHandleHash, std::equal_to<>> instantiation_to_pattern_;

	// Set of StringHandles that were registered as class templates (TemplateClassDeclarationNode).
	// Used by isClassTemplate() for O(1) exact-name lookup, avoiding substring searches
	// and false positives from unqualified-name fallbacks in lookupTemplate().
	std::unordered_set<StringHandle, StringHandleHash> class_template_names_;

	// Set of StringHandles that are pattern struct names (partial specialization patterns).
	// Used by isPatternStructName() for O(1) lookup.
	std::unordered_set<StringHandle, StringHandleHash> pattern_struct_names_;

	// Map from pattern struct name to its base template name (non-string-based reverse lookup).
	// E.g., StringHandle("Container$pattern_TP") → StringHandle("Container")
	// Used by getPatternBaseTemplateName() to recover the base template name without parsing strings.
	std::unordered_map<StringHandle, StringHandle, StringHandleHash, std::equal_to<>> pattern_to_base_name_;

	// Pattern type records keyed by the canonical partial-pattern environment.
	std::unordered_map<uint32_t, TypeInfo*> partial_pattern_type_infos_;

	// Counter that makes synthesized partial-specialization pattern names unique
	// for the legacy name-keyed fallback and registry spellings. It is not
	// pattern identity; schemas use the canonical environment instead.
	std::atomic<size_t> pattern_identity_ordinal{0};

public:
	// Counter for disambiguating constrained partial specialization pattern names.
	// Lives here (rather than as a static local) so that clear() resets it between
	// translation units processed in a single compiler invocation.
	std::atomic<size_t> constrained_pattern_counter{0};
};

// Global template registry
extern TemplateRegistry gTemplateRegistry;

// ============================================================================
// Template name extraction helper
// ============================================================================

/**
 * Extract the base template name from an instantiated name.
 *
 * Checks getTypesByNameMap() for the name — if the TypeInfo has
 * isTemplateInstantiation() metadata, returns baseTemplateName() directly.
 * Returns empty string_view if the name is not a template instantiation.
 */
inline std::string_view extractBaseTemplateName(std::string_view name) {
	auto name_handle = StringTable::getOrInternStringHandle(name);
	auto type_it = getTypesByNameMap().find(name_handle);
	if (type_it != getTypesByNameMap().end() && type_it->second->isTemplateInstantiation()) {
		return StringTable::getStringView(type_it->second->baseTemplateName());
	}
	return {};
}

// ============================================================================
// Lazy Template Member Function Instantiation Registry
// ============================================================================

// Information needed to instantiate a template member function on-demand

// Lazy registries and ConceptRegistry split out for maintainability.
#include "TemplateRegistry_Lazy.h"  // LazyMemberInstantiationRegistry, LazyClassInstantiationRegistry, ConceptRegistry, etc.
