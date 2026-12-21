#include "AstNodeTypes.h"
#include "TemplateEnvironment.h"

#include "CanonicalTypeAdapter.h"
#include "ChunkedAnyVector.h"
#include "CompileError.h"
#include "TemplateRegistry_Pattern.h"
#include "TemplateRegistry_Types.h"

#include <algorithm>
#include <unordered_set>

const TemplateTypeArg* TemplateEnvironment::findOne(StringHandle name) const {
	for (const TemplateBinding& binding : bindings) {
		if (binding.name != name || binding.is_pack || binding.args.empty()) {
			continue;
		}
		return &binding.args.front();
	}
	return parent != nullptr ? parent->findOne(name) : nullptr;
}

std::span<const TemplateTypeArg> TemplateEnvironment::findPack(StringHandle name) const {
	for (const TemplateBinding& binding : bindings) {
		if (binding.name != name || !binding.is_pack) {
			continue;
		}
		return std::span<const TemplateTypeArg>(binding.args.data(), binding.args.size());
	}
	return parent != nullptr ? parent->findPack(name) : std::span<const TemplateTypeArg>{};
}

void TemplateEnvironment::overlayBindings(const TemplateEnvironment& source) {
	std::vector<const TemplateEnvironment*> scopes;
	for (const TemplateEnvironment* scope = &source; scope != nullptr; scope = scope->parent) scopes.push_back(scope);
	for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) {
		for (const TemplateBinding& entry : (*scope)->bindings) {
			auto existing = std::find_if(bindings.begin(), bindings.end(), [&](const TemplateBinding& prior) { return prior.name == entry.name; });
			if (existing == bindings.end()) bindings.push_back(entry);
			else *existing = entry;
		}
	}
}

static std::optional<TypeId> bindClassPointerValue(CanonicalTypeTable& table, const TypeSpecifierNode& type, const TemplateTypeArg& argument, TypeId base) {
	using Kind = FlashCpp::NonTypeValueIdentityKind;
	const auto category = type.category();
	const bool member = category == TypeCategory::MemberObjectPointer || category == TypeCategory::MemberFunctionPointer;
	if (!member && category != TypeCategory::FunctionPointer) {
		const bool record = category == TypeCategory::Struct && !type.has_template_specialization() && resolveNamedTypeEntity(type);
		if ((!base && !is_primitive_type(category) && !record) || (type.has_ordered_declarator() && !hasPointerOnlyOrderedDeclarator(type))) {
			return std::nullopt;
		}
	}
	const auto* source = argument.typedValueIdentity();
	const auto imported = base ? importCanonicalShapedBase(table, type, CanonicalTypeImportContext::Exact, base) : importCanonicalType(table, type);
	if (imported.status != CanonicalTypeImportStatus::Supported || table.hasDependentTypeComponents(imported.type)) {
		return std::nullopt;
	}
	const TypeId destination = table.withoutTopLevelQualifiers(imported.type);
	// A converted null may already be classified by its destination, or flattened
	// to zero. A named address without a published target is never a null.
	if (!source) {
		return argument.value == 0 ? tryImportCanonicalStructuralNullPointer(table, destination) : std::nullopt;
	}
	if (source->kind == Kind::MemberPointer && source->canonical_member_pointer_value) {
		const TypeId value = source->canonical_member_pointer_value;
		// Owner adjustments and signature conversions need explicit conversion support.
		if (table.node(value).child != destination) {
			return std::nullopt;
		}
		return value;
	}
	const bool null_address = (source->kind == Kind::ObjectPointer || source->kind == Kind::FunctionPointer) && !source->object_target &&
		!source->entity_name.isValid() && !source->canonical_function_type && source->pointer_offset == 0;
	if (source->kind == Kind::Nullptr || null_address || (source->kind == Kind::MemberPointer && !source->member_name.isValid())) {
		return tryImportCanonicalStructuralNullPointer(table, destination);
	}
	return tryImportCanonicalPointerIdentityValue(table, *source, destination);
}

static bool isConcreteClassValueArgument(const TemplateTypeArg& argument) {
	return argument.is_value && !argument.is_dependent && !argument.is_pack && !argument.dependent_name.isValid() && !argument.dependent_expr.has_value();
}

static std::optional<TypeId> convertClassValue(CanonicalTypeTable& table, const TypeSpecifierNode& type, const TemplateTypeArg& argument, TypeId base) {
	const auto* identity = argument.typedValueIdentity();
	if (identity && identity->kind == FlashCpp::NonTypeValueIdentityKind::StructuralClass) {
		return tryImportCanonicalStructuralValue(table, identity->structural_value);
	}
	if (type.is_reference()) {
		return std::nullopt;
	}
	const auto category = type.category();
	if (category == TypeCategory::MemberObjectPointer || category == TypeCategory::MemberFunctionPointer || category == TypeCategory::FunctionPointer ||
		type.runtime_pointer_depth() != 0) {
		return bindClassPointerValue(table, type, argument, base);
	}
	if (argument.has_typed_value_identity) {
		return std::nullopt;
	}
	// The argument may reach binding through substitution without having been
	// normalized against the resolved primary. Convert the projection to the
	// declared destination before publishing its canonical value.
	if (!is_integer_type(type.category()) && type.category() != TypeCategory::Bool && type.category() != TypeCategory::Enum) {
		return std::nullopt;
	}
	const TypeIndex destination = type.type_index();
	const int64_t converted = static_cast<int64_t>(
		normalizeIntegralImmediateValue(static_cast<uint64_t>(argument.value), type.category(), get_type_size_bits(type.category())));
	return tryImportCanonicalIntegralValue(table, destination.is_valid() ? destination : nativeTypeIndex(type.category()), converted);
}

// A top-level parameter list is parsed before the template body. Its
// T* retains T's registered slot even when no parameter name was stamped.
static bool needsClassPointerSubstitution(const TypeSpecifierNode& type) {
	return type.category() == TypeCategory::UserDefined && type.runtime_pointer_depth() != 0 && !type.has_function_signature() &&
		!type.has_dependent_name_type() && !type.has_template_specialization();
}

// Only the parameter index repeats. Each expanded argument still owns its
// value, expression and lifetime. Keep unresolved expansions unbound.
static const TemplateParameterNode* classValueParameter(ClassValueSite site) {
	if (site.parameters.empty() || site.index >= site.arguments.size() || !isConcreteClassValueArgument(site.arguments[site.index])) {
		return nullptr;
	}
	const size_t index = std::min(site.index, site.parameters.size() - 1);
	const auto& parameter = site.parameters[index];
	if (parameter.kind() != TemplateParameterKind::NonType || !parameter.has_type()) {
		return nullptr;
	}
	if (!parameter.is_variadic()) {
		return index == site.index ? &parameter : nullptr;
	}
	const auto& type = parameter.type_specifier_node();
	if (index + 1 != site.parameters.size() || (!is_integer_type(type.category()) && type.category() != TypeCategory::Bool) ||
		type.runtime_pointer_depth() != 0 || type.is_reference() || type.has_function_signature()) {
		return nullptr;
	}
	return &parameter;
}

CanonicalValueBinding tryConvertClassTemplateValue(CanonicalTypeTable& table, ClassValueSite site) {
	const auto* parameter = classValueParameter(site);
	if (!parameter) {
		return {};
	}
	const auto& argument = site.arguments[site.index];
	const auto prior = argument.class_value_binding;
	if (!prior.isUnbound() && !prior.isDeferred() && !table.resolveValue(prior)) {
		return CanonicalValueBinding::unsupported();
	}
	const auto& type = parameter->type_specifier_node();
	// The parser normalizes each element against its integral parameter.
	// Reject an unconverted projection instead of publishing its source type.
	if (parameter->is_variadic() && (argument.has_typed_value_identity || argument.type_index.category() != type.category())) {
		return CanonicalValueBinding::unsupported();
	}
	TypeId base;
	if (needsClassPointerSubstitution(type)) {
		// Match the parser registration within this parameter list. A type
		// from an enclosing template cannot select a local argument by name.
		for (size_t i = 0; i < site.index; ++i) {
			const auto& earlier = site.parameters[i];
			if (earlier.is_variadic()) {
				return CanonicalValueBinding::unsupported();
			}
			const auto slot = earlier.registered_type_index();
			if (earlier.kind() != TemplateParameterKind::Type || !slot.is_valid() || slot != type.type_index() || slot.category() != type.category()) {
				continue;
			}
			const auto& actual = site.arguments[i];
			if (!actual.isTypeArgument() || actual.is_pack) {
				return CanonicalValueBinding::unsupported();
			}
			if (actual.is_dependent || actual.dependent_name.isValid() || actual.dependent_expr.has_value()) {
				return CanonicalValueBinding::deferred();
			}
			const auto syntax = typeSpecifierFromTemplateTypeArgProjection(actual);
			if (!is_primitive_type(syntax.category()) || syntax.is_reference() || syntax.is_array() || syntax.has_function_signature() ||
				actual.pointer_depth != 0 || syntax.has_ordered_declarator()) {
				return CanonicalValueBinding::unsupported();
			}
			const auto imported = importCanonicalType(table, syntax);
			if (imported.status != CanonicalTypeImportStatus::Supported || table.hasDependentTypeComponents(imported.type)) {
				return CanonicalValueBinding::unsupported();
			}
			base = imported.type;
			break;
		}
		if (!base) {
			return CanonicalValueBinding::unsupported();
		}
	}
	const auto value = convertClassValue(table, type, argument, base);
	return value ? table.publishValue(*value) : CanonicalValueBinding::unsupported();
}

// Syntax may precede materialization. A deferred destination needs the
// current argument list even when the value expression itself is concrete.
std::optional<TypeId> tryImportClassScalarValue(CanonicalTypeTable& table, ClassValueSite site) {
	const auto* parameter = classValueParameter(site);
	if (!parameter) {
		return std::nullopt;
	}
	const auto binding = site.arguments[site.index].class_value_binding;
	if (binding.isUnbound() || binding.isDeferred() || needsClassPointerSubstitution(parameter->type_specifier_node())) {
		return table.resolveValue(tryConvertClassTemplateValue(table, site));
	}
	return table.resolveValue(binding);
}

// A nonterminal pack makes its own extent and the following positions ambiguous.
static std::span<const TemplateParameterNode> unambiguousClassParameters(std::span<const TemplateParameterNode> parameters) {
	const auto pack = std::find_if(parameters.begin(), parameters.end(), [](const auto& parameter) {
		return parameter.is_variadic();
	});
	if (pack == parameters.end() || pack + 1 == parameters.end()) {
		return parameters;
	}
	return parameters.first(static_cast<size_t>(pack - parameters.begin()));
}

static CanonicalValueBinding bindClassValue(ClassValueSite site) {
	const auto& argument = site.arguments[site.index];
	if (!isConcreteClassValueArgument(argument)) {
		return {};
	}
	if (argument.class_value_binding.isUnbound()) {
		const auto* identity = argument.typedValueIdentity();
		if (identity && identity->kind == FlashCpp::NonTypeValueIdentityKind::StructuralClass) {
			return {};
		}
	}
	return tryConvertClassTemplateValue(requireFrontendContext().canonicalTypes(), site);
}

void bindClassTemplateValues(std::span<const TemplateParameterNode> parameters, std::span<TemplateTypeArg> arguments) {
	parameters = unambiguousClassParameters(parameters);
	for (size_t i = 0; i < arguments.size(); ++i) {
		auto& argument = arguments[i];
		argument.class_value_binding = bindClassValue({parameters, arguments, i});
	}
}

TemplateArgInfoVector collectBoundClassArguments(std::span<const TemplateParameterNode> parameters, std::span<const TemplateTypeArg> arguments) {
	parameters = unambiguousClassParameters(parameters);
	TemplateArgInfoVector result;
	result.reserve(arguments.size());
	for (size_t i = 0; i < arguments.size(); ++i) {
		result.push_back(toTemplateArgInfo(arguments[i]));
		auto& info = result.back();
		info.class_value_binding = bindClassValue({parameters, arguments, i});
	}
	return result;
}

TypeInfo::TemplateArgInfo toTemplateArgInfo(const TemplateTypeArg& arg) {
	TypeInfo::TemplateArgInfo info;
	info.type_index = arg.type_index; // carries both index and TypeCategory
	info.pointer_depth = arg.pointer_depth;
	info.pointer_cv_qualifiers = arg.pointer_cv_qualifiers;
	info.ref_qualifier = arg.ref_qualifier;
	info.cv_qualifier = arg.cv_qualifier;
	info.is_array = arg.is_array;
	info.pointee_array_declarator = arg.pointee_array_declarator;
	info.has_unsized_outer_array_dimension = arg.has_unsized_outer_array_dimension;
	info.array_dimensions.assign(arg.array_dimensions.begin(), arg.array_dimensions.end());
	info.ordered_declarator = arg.ordered_declarator;
	info.array_dimension_parameter_names.assign(
		arg.array_dimension_parameter_names.begin(),
		arg.array_dimension_parameter_names.end());
	info.is_value = arg.is_value;
	info.is_pack = arg.is_pack;
	info.dependent_name = arg.dependent_name;
	info.function_signature() = arg.copyFunctionSignature();
	info.dependent_expr() = arg.dependent_expr;
	info.is_template_template_arg = arg.is_template_template_arg;
	info.template_name = arg.template_name_handle;
	info.template_decl_id = arg.template_decl_id;
	if (arg.template_owner_specialization) {
		info.set_template_owner_specialization(arg.template_owner_specialization);
	}
	info.member_pointer_kind = arg.member_pointer_kind;
	info.member_class_name = arg.member_class_name;
	info.injected_class_declaration = arg.injected_class_declaration;
	// Default: store the integer value. For pointer/reference/function-pointer NTTPs with
	// a named entity, also preserve the explicit identity kind and entity name in the
	// dedicated fields so the roundtrip through toTemplateTypeArg is lossless.
	info.value = arg.value;
	info.nttp_expr = arg.nttp_expr;
	info.class_value_binding = arg.class_value_binding;
	if (arg.has_typed_value_identity) {
		const auto& id = *arg.typedValueIdentity();
		info.nttp_kind = id.kind;
		if (id.entity_name.isValid()) {
			info.nttp_entity_name = id.entity_name;
		}
		info.nttp_object_target = id.object_target;
		info.nttp_address_source = id.kind == FlashCpp::NonTypeValueIdentityKind::MemberPointer ? id.canonical_member_pointer_value : id.canonical_function_type;
		if (id.member_name.isValid()) {
			info.nttp_member_name = id.member_name;
		}
		if (id.member_class_name.isValid()) {
			info.member_class_name = id.member_class_name;
		}
		info.structural_value = id.structural_value;
		info.nttp_pointer_offset = id.kind == FlashCpp::NonTypeValueIdentityKind::MemberPointer
			? id.value
			: id.pointer_offset;
	}
	return info;
}

TemplateTypeArg toTemplateTypeArg(const TypeInfo::TemplateArgInfo& arg) {
	TemplateTypeArg ta;
	ta.type_index = arg.type_index;
	ta.is_value = arg.is_value;
	ta.is_pack = arg.is_pack;
	ta.cv_qualifier = arg.cv_qualifier;
	ta.ref_qualifier = arg.ref_qualifier;
	ta.pointer_depth = static_cast<uint8_t>(arg.pointer_depth);
	ta.is_array = arg.is_array;
	ta.pointee_array_declarator = arg.pointee_array_declarator;
	ta.has_unsized_outer_array_dimension = arg.has_unsized_outer_array_dimension;
	ta.array_dimensions.assign(arg.array_dimensions.begin(), arg.array_dimensions.end());
	ta.ordered_declarator = arg.ordered_declarator;
	ta.array_dimension_parameter_names.assign(
		arg.array_dimension_parameter_names.begin(),
		arg.array_dimension_parameter_names.end());
	ta.pointer_cv_qualifiers = arg.pointer_cv_qualifiers;
	ta.dependent_name = arg.dependent_name;
	ta.dependent_expr = arg.dependent_expr();
	ta.assignFunctionSignature(arg.function_signature());
	ta.is_dependent = arg.dependent_name.isValid() || arg.dependent_expr().has_value();
	ta.is_template_template_arg = arg.is_template_template_arg;
	ta.template_name_handle = arg.template_name;
	ta.template_decl_id = arg.template_decl_id;
	ta.template_owner_specialization = arg.template_owner_specialization();
	ta.member_pointer_kind = arg.member_pointer_kind;
	ta.member_class_name = arg.member_class_name;
	ta.injected_class_declaration = arg.injected_class_declaration;
	ta.nttp_expr = arg.nttp_expr;
	if (arg.is_value) {
		const bool has_explicit_nttp_identity =
			arg.nttp_kind != FlashCpp::NonTypeValueIdentityKind::Integral ||
			arg.nttp_entity_name.isValid() ||
			arg.nttp_object_target ||
			arg.nttp_address_source ||
			arg.nttp_member_name.isValid() ||
			arg.nttp_pointer_offset != 0;
		if (has_explicit_nttp_identity) {
			// Restore typed NTTP identity using the explicitly stored fields — no inference needed.
			switch (arg.nttp_kind) {
			case FlashCpp::NonTypeValueIdentityKind::FunctionPointer: {
				auto identity = FlashCpp::NonTypeValueIdentity::makeFunctionPointer(arg.type_index, arg.nttp_entity_name, arg.nttp_object_target);
				identity.canonical_function_type = arg.nttp_address_source;
				ta.setValueIdentity(identity);
				break;
			}
			case FlashCpp::NonTypeValueIdentityKind::Reference:
				if (arg.nttp_entity_name.isValid()) {
					ta.setValueIdentity(FlashCpp::NonTypeValueIdentity::makeReference(arg.type_index, arg.nttp_entity_name));
				} else {
					ta.value = arg.intValue();
				}
				break;
			case FlashCpp::NonTypeValueIdentityKind::ObjectPointer:
				ta.setValueIdentity(FlashCpp::NonTypeValueIdentity::makeObjectPointer(arg.type_index, arg.nttp_entity_name, arg.nttp_pointer_offset,
					arg.nttp_object_target));
				break;
			case FlashCpp::NonTypeValueIdentityKind::MemberPointer: {
				FlashCpp::NonTypeValueIdentity identity = FlashCpp::NonTypeValueIdentity::makeMemberPointer(
					arg.type_index,
					arg.nttp_member_name,
					arg.nttp_pointer_offset,
					arg.member_class_name);
				identity.canonical_member_pointer_value = arg.nttp_address_source;
				ta.setValueIdentity(identity);
				break;
			}
			case FlashCpp::NonTypeValueIdentityKind::Nullptr:
				ta.setValueIdentity(FlashCpp::NonTypeValueIdentity::makeNullptr(arg.type_index));
				break;
			case FlashCpp::NonTypeValueIdentityKind::StructuralClass:
				ta.setValueIdentity(FlashCpp::NonTypeValueIdentity::makeStructuralClass(
					arg.type_index,
					arg.structural_value));
				break;
			default:
				ta.value = arg.intValue();
				break;
			}
		} else {
			ta.value = arg.intValue();
		}
	}
	ta.class_value_binding = arg.class_value_binding;
	return ta;
}

TemplateArgInfoVector toTemplateArgInfoList(std::span<const TemplateTypeArg> args) {
	TemplateArgInfoVector result;
	result.reserve(args.size());
	for (const TemplateTypeArg& arg : args) {
		result.push_back(toTemplateArgInfo(arg));
	}
	return result;
}

TemplateArgumentVector toTemplateTypeArgList(std::span<const TypeInfo::TemplateArgInfo> args) {
	TemplateArgumentVector result;
	result.reserve(args.size());
	for (const TypeInfo::TemplateArgInfo& arg : args) {
		result.push_back(toTemplateTypeArg(arg));
	}
	return result;
}

namespace {

TemplateParameterKind inferBindingKind(const TypeInfo::TemplateArgInfo& arg) {
	if (arg.is_template_template_arg) {
		return TemplateParameterKind::Template;
	}
	if (arg.is_value) {
		return TemplateParameterKind::NonType;
	}
	return TemplateParameterKind::Type;
}

TemplateParameterKind inferBindingKind(const TemplateTypeArg& arg) {
	if (arg.is_template_template_arg) {
		return TemplateParameterKind::Template;
	}
	if (arg.is_value) {
		return TemplateParameterKind::NonType;
	}
	return TemplateParameterKind::Type;
}

void appendContextBindings(
	const TypeInfo::InstantiationContext* context,
	TemplateVector<TemplateBinding, 4>& out_bindings) {
	if (context == nullptr) {
		return;
	}
	if (context->hasInstantiationContextBindings()) {
		for (const TypeInfo::InstantiationContext::Binding& context_binding : context->bindings) {
			TemplateBinding binding;
			binding.name = context_binding.name;
			binding.kind = static_cast<TemplateParameterKind>(context_binding.kind);
			binding.is_pack = context_binding.is_pack;
			binding.args.reserve(context_binding.args.size());
			for (const TypeInfo::TemplateArgInfo& arg_info : context_binding.args) {
				binding.args.push_back(toTemplateTypeArg(arg_info));
			}
			binding.is_pack |= (binding.args.size() > 1);
			out_bindings.push_back(std::move(binding));
		}
		appendContextBindings(context->parent, out_bindings);
		return;
	}

	const size_t binding_count = std::min(context->param_names.size(), context->param_args().size());
	for (size_t i = 0; i < binding_count;) {
		TemplateBinding binding;
		binding.name = context->param_names[i];
		TemplateTypeArg arg = toTemplateTypeArg(context->param_args()[i]);
		binding.kind = inferBindingKind(arg);
		binding.is_pack = arg.is_pack;
		binding.args.push_back(std::move(arg));

		size_t next_index = i + 1;
		while (next_index < binding_count && context->param_names[next_index] == binding.name) {
			binding.is_pack = true;
			binding.args.push_back(toTemplateTypeArg(context->param_args()[next_index]));
			++next_index;
		}
		out_bindings.push_back(std::move(binding));
		i = next_index;
	}
	appendContextBindings(context->parent, out_bindings);
}

// Build only the bindings introduced by the current scope. Parent bindings stay
// in their own snapshot node so nested snapshots can share the parent chain.
TemplateVector<TemplateBindingSnapshot, 4> buildSnapshotBindingsForCurrentScope(
	std::span<const StringHandle> param_names,
	std::span<const TypeInfo::TemplateArgInfo> args) {
	TemplateVector<TemplateBindingSnapshot, 4> bindings;
	const size_t pair_count = std::min(param_names.size(), args.size());
	bindings.reserve(pair_count);
	for (size_t i = 0; i < pair_count; ++i) {
		if (!bindings.empty() &&
			bindings.back().name == param_names[i]) {
			TemplateBindingSnapshot& prior = bindings.back();
			prior.is_pack = true;
			prior.args.push_back(args[i]);
			continue;
		}
		TemplateBindingSnapshot binding;
		binding.name = param_names[i];
		binding.kind = inferBindingKind(args[i]);
		binding.is_pack = args[i].is_pack;
		binding.args.push_back(args[i]);
		bindings.push_back(std::move(binding));
	}
	return bindings;
}

template <typename Fn>
void forEachTemplateEnvironmentSnapshotBinding(
	const TemplateEnvironmentSnapshotNode* node,
	Fn&& fn) {
	// Walk parent-first so legacy replay and environment reconstruction see the
	// same outer-to-inner binding order that flattened snapshots previously had.
	TemplateVector<const TemplateEnvironmentSnapshotNode*, 4> chain;
	for (const TemplateEnvironmentSnapshotNode* current = node;
		current != nullptr;
		current = current->parent) {
		chain.push_back(current);
	}
	for (size_t i = chain.size(); i > 0; --i) {
		for (const TemplateBindingSnapshot& binding : chain[i - 1]->bindings) {
			fn(binding);
		}
	}
}

size_t countTemplateEnvironmentSnapshotBindings(
	const TemplateEnvironmentSnapshotNode* node) {
	// Count one entry per stored binding segment across the full parent chain.
	size_t count = 0;
	for (const TemplateEnvironmentSnapshotNode* current = node;
		current != nullptr;
		current = current->parent) {
		count += current->bindings.size();
	}
	return count;
}

size_t countTemplateEnvironmentSnapshotLegacyEntries(
	const TemplateEnvironmentSnapshotNode* node) {
	// Legacy param/arg views expand packs back into one entry per argument, so
	// reserve using that expanded count across the full parent chain.
	size_t count = 0;
	for (const TemplateEnvironmentSnapshotNode* current = node;
		current != nullptr;
		current = current->parent) {
		for (const TemplateBindingSnapshot& binding : current->bindings) {
			count += binding.is_pack
				? binding.args.size()
				: static_cast<size_t>(!binding.args.empty());
		}
	}
	return count;
}

TemplateEnvironmentSnapshot publishTemplateEnvironmentSnapshot(TemplateVector<TemplateBindingSnapshot, 4>&& bindings,
	const TemplateEnvironmentSnapshot* parent) {
	if (bindings.empty()) {
		// Keep empty snapshots pointer-free, but preserve an existing parent chain
		// when this scope introduces no new bindings.
		return parent != nullptr ? *parent : TemplateEnvironmentSnapshot{};
	}
	TemplateEnvironmentSnapshotNode& node =
		gChunkedAnyStorage.emplace_back<TemplateEnvironmentSnapshotNode>();
	node.parent = parent != nullptr ? parent->node : nullptr;
	node.bindings = std::move(bindings);
	return {&node};
}

} // namespace

TemplateEnvironmentSnapshot buildTemplateEnvironmentSnapshot(std::span<const StringHandle> param_names, std::span<const TypeInfo::TemplateArgInfo> args,
	const TemplateEnvironmentSnapshot* parent) {
	return publishTemplateEnvironmentSnapshot(buildSnapshotBindingsForCurrentScope(param_names, args), parent);
}

TemplateEnvironmentSnapshot buildTemplateEnvironmentSnapshot(
	std::span<const StringHandle> param_names,
	std::span<const TypeInfo::TemplateArgInfo> args) {
	return buildTemplateEnvironmentSnapshot(param_names, args, nullptr);
}

TemplateEnvironmentSnapshot tryBuildDeducedTemplatePackSnapshot(std::span<const TemplateParameterNode> params, std::span<const TemplateTypeArg> args,
	const TemplateEnvironmentSnapshot* parent) {
	if (std::ranges::count_if(params, &TemplateParameterNode::is_variadic) != 1) {
		return {};
	}
	for (const TemplateParameterNode& param : params) {
		if (param.kind() != TemplateParameterKind::Type && param.kind() != TemplateParameterKind::NonType) {
			return {};
		}
	}
	const size_t fixed_count = params.size() - 1;
	if (args.size() < fixed_count) {
		throw InternalError("Deduced constructor template is missing an argument");
	}

	// Successful deduction supplies a single argument for every fixed parameter.
	// Preserve a binding for the pack even when it consumes no arguments.
	const size_t pack_size = args.size() - fixed_count;
	TemplateVector<TemplateBindingSnapshot, 4> bindings;
	bindings.reserve(params.size());
	size_t offset = 0;
	for (const TemplateParameterNode& param : params) {
		bindings.emplace_back();
		auto& binding = bindings.back();
		binding.name = param.nameHandle();
		binding.kind = param.kind();
		binding.is_pack = param.is_variadic();
		const size_t count = binding.is_pack ? pack_size : 1;
		binding.args.reserve(count);
		for (const TemplateTypeArg& arg : args.subspan(offset, count)) {
			binding.args.push_back(toTemplateArgInfo(arg));
		}
		offset += count;
	}
	return publishTemplateEnvironmentSnapshot(std::move(bindings), parent);
}

bool hasTemplateEnvironmentSnapshotBindings(const TemplateEnvironmentSnapshot& snapshot) {
	return snapshot.node != nullptr;
}

void populateTemplateEnvironmentLegacyViews(
	const TemplateEnvironmentSnapshot& snapshot,
	TemplateParamNameVector& out_param_names,
	TemplateArgInfoVector& out_args) {
	out_param_names.clear();
	out_args.clear();
	const size_t entry_count = countTemplateEnvironmentSnapshotLegacyEntries(snapshot.node);
	out_param_names.reserve(entry_count);
	out_args.reserve(entry_count);
	forEachTemplateEnvironmentSnapshotBinding(
		snapshot.node,
		[&](const TemplateBindingSnapshot& binding) {
			if (binding.is_pack) {
				for (const auto& arg : binding.args) {
					out_param_names.push_back(binding.name);
					out_args.push_back(arg);
				}
				return;
			}

			if (binding.args.empty()) {
				return;
			}
			out_param_names.push_back(binding.name);
			out_args.push_back(binding.args.front());
		});
}

static void populateTemplateEnvironment(TemplateEnvironment& environment, std::span<const TemplateParameterNode> params,
	std::span<const TemplateTypeArg> args, const TemplateEnvironment* parent) {
	environment.bindings.clear();
	environment.parent = parent;
	environment.bindings.reserve(params.size());

	size_t arg_index = 0;
	for (size_t i = 0; i < params.size(); ++i) {
		const TemplateParameterNode& param = params[i];
		TemplateBinding binding;
		binding.name = param.nameHandle();
		binding.kind = param.kind();
		binding.is_pack = param.is_variadic();

		if (binding.is_pack) {
			const size_t pack_size = countTemplatePackArguments(params, args, i, arg_index);
			binding.args.reserve(pack_size);
			for (size_t pack_index = 0; pack_index < pack_size && (arg_index + pack_index) < args.size(); ++pack_index) {
				binding.args.push_back(args[arg_index + pack_index]);
			}
			arg_index += pack_size;
			environment.bindings.push_back(std::move(binding));
			continue;
		}

		if (arg_index < args.size()) {
			binding.args.push_back(args[arg_index]);
			++arg_index;
		}
		environment.bindings.push_back(std::move(binding));
	}
}

TemplateEnvironment buildTemplateEnvironment(std::span<const TemplateParameterNode> params, std::span<const TemplateTypeArg> args,
	const TemplateEnvironment* parent) {
	TemplateEnvironment environment;
	populateTemplateEnvironment(environment, params, args, parent);
	return environment;
}

TemplateEnvironment buildTemplateEnvironment(const TemplateEnvironmentSnapshot& snapshot) {
	TemplateEnvironment environment;
	environment.bindings.reserve(countTemplateEnvironmentSnapshotBindings(snapshot.node));
	forEachTemplateEnvironmentSnapshotBinding(
		snapshot.node,
		[&](const TemplateBindingSnapshot& snapshot_binding) {
			TemplateBinding binding;
			binding.name = snapshot_binding.name;
			binding.kind = snapshot_binding.kind;
			binding.is_pack = snapshot_binding.is_pack;
			binding.args.reserve(snapshot_binding.args.size());
			for (const TypeInfo::TemplateArgInfo& snapshot_arg : snapshot_binding.args) {
				binding.args.push_back(toTemplateTypeArg(snapshot_arg));
			}
			environment.bindings.push_back(std::move(binding));
		});
	return environment;
}

TemplateEnvironment buildTemplateEnvironment(const OuterTemplateBinding& binding) {
	if (!binding.bindings.empty()) {
		TemplateEnvironment environment;
		environment.bindings.reserve(binding.bindings.size());
		for (const TemplateBinding& retained_binding : binding.bindings) {
			environment.bindings.push_back(retained_binding);
		}
		return environment;
	}

	TemplateParameterVector params;
	params.reserve(binding.params.size());
	for (const ASTNode& param_node : binding.params) {
		if (!param_node.is<TemplateParameterNode>()) {
			continue;
		}
		params.push_back(param_node.as<TemplateParameterNode>());
	}
	if (!params.empty()) {
		return buildTemplateEnvironment(
			std::span<const TemplateParameterNode>(params.data(), params.size()),
			std::span<const TemplateTypeArg>(binding.all_args.data(), binding.all_args.size()),
			nullptr);
	}

	TemplateEnvironment environment;
	if (binding.param_names.size() != binding.param_args.size()) {
		if (binding.all_args.empty() || binding.param_names.empty()) {
			return environment;
		}
	}

	const std::span<const TemplateTypeArg> source_args =
		!binding.all_args.empty()
			? std::span<const TemplateTypeArg>(binding.all_args.data(), binding.all_args.size())
			: std::span<const TemplateTypeArg>(binding.param_args.data(), binding.param_args.size());
	const size_t pair_count = std::min(binding.param_names.size(), source_args.size());
	environment.bindings.reserve(pair_count);
	for (size_t i = 0; i < pair_count;) {
		TemplateBinding entry;
		entry.name = binding.param_names[i];
		entry.kind = inferBindingKind(source_args[i]);
		entry.args.push_back(source_args[i]);

		size_t next_index = i + 1;
		while (next_index < pair_count && binding.param_names[next_index] == entry.name) {
			entry.is_pack = true;
			entry.args.push_back(source_args[next_index]);
			++next_index;
		}
		if (next_index == pair_count && source_args.size() > pair_count) {
			entry.is_pack = true;
			for (size_t extra = pair_count; extra < source_args.size(); ++extra) {
				entry.args.push_back(source_args[extra]);
			}
		}
		environment.bindings.push_back(std::move(entry));
		i = next_index;
	}
	return environment;
}

static TemplateParameterNode makeOuterTemplateParameter(const TemplateBinding& binding, const TemplateTypeArg* first_arg) {
	const Token token(Token::Type::Identifier, StringTable::getStringView(binding.name), 0, 0, 0);
	TemplateParameterNode parameter(binding.name, token);
	if (binding.kind == TemplateParameterKind::NonType) {
		if (first_arg == nullptr) {
			throw InternalError("Cannot rebuild non-type template parameter without its declared type");
		}
		const TypeIndex parameter_type_index = first_arg->type_index.is_valid() ? first_arg->type_index : nativeTypeIndex(first_arg->typeEnum());
		if (!parameter_type_index.is_valid()) throw InternalError("Non-type template argument has no concrete declared type");
		const TypeSpecifierNode parameter_type(parameter_type_index, SizeInBits{get_type_size_bits(first_arg->typeEnum())}, token,
			CVQualifier::None, ReferenceQualifier::None);
		parameter = TemplateParameterNode(binding.name, parameter_type, token);
	} else if (binding.kind == TemplateParameterKind::Template) {
		throw InternalError("Cannot rebuild template-template parameter without its nested parameter list");
	}
	parameter.set_variadic(binding.is_pack);
	return parameter;
}

void populateOuterTemplateBinding(const TemplateEnvironment& environment, std::span<const TemplateParameterNode> params,
	OuterTemplateBinding& out_binding) {
	out_binding.bindings.clear();
	out_binding.param_names.clear();
	out_binding.param_args.clear();
	out_binding.params.clear();
	out_binding.all_args.clear();

	// Contexts may carry a native type as TypeIndex{0, category}. Publish the
	// canonical native slot so substituted member types remain concrete.
	auto canonicalizeArgument = [](TemplateTypeArg argument) {
		if (!argument.is_value && !argument.type_index.is_valid()) {
			TypeIndex native_index = nativeTypeIndex(argument.category());
			if (native_index.is_valid()) {
				argument.type_index = native_index;
			}
		}
		return argument;
	};

	TemplateVector<const TemplateEnvironment*, 4> chain;
	for (const TemplateEnvironment* current = &environment; current != nullptr; current = current->parent) {
		chain.push_back(current);
	}
	size_t binding_count = 0;
	for (const TemplateEnvironment* scope : chain) {
		binding_count += scope->bindings.size();
	}
	out_binding.bindings.reserve(binding_count);
	out_binding.param_names.reserve(binding_count);
	out_binding.param_args.reserve(binding_count);
	out_binding.params.reserve(binding_count);
	for (size_t scope_index = chain.size(); scope_index > 0; --scope_index) {
		for (const TemplateBinding& binding : chain[scope_index - 1]->bindings) {
			TemplateBinding normalized_binding = binding;
			for (TemplateTypeArg& argument : normalized_binding.args) {
				argument = canonicalizeArgument(argument);
			}
			out_binding.bindings.push_back(normalized_binding);
			out_binding.param_names.push_back(binding.name);

			const TemplateTypeArg* first_arg = normalized_binding.args.empty() ? nullptr : &normalized_binding.args.front();
			if (first_arg != nullptr) {
				out_binding.param_args.push_back(*first_arg);
			} else {
				out_binding.param_args.push_back(TemplateTypeArg());
			}
			for (const TemplateTypeArg& arg : normalized_binding.args) {
				out_binding.all_args.push_back(arg);
			}

			const auto param = std::find_if(params.begin(), params.end(), [&](const TemplateParameterNode& candidate) {
				return candidate.nameHandle() == binding.name && candidate.kind() == binding.kind;
			});
			TemplateParameterNode parameter = param != params.end() ? *param : makeOuterTemplateParameter(normalized_binding, first_arg);
			if (parameter.is_variadic() != binding.is_pack) {
				parameter.set_variadic(binding.is_pack);
			}
			out_binding.params.push_back(ASTNode::emplace_node<TemplateParameterNode>(std::move(parameter)));
		}
	}
}

TemplateEnvironment buildTemplateEnvironment(const TypeInfo::InstantiationContext& context) {
	TemplateEnvironment environment;
	appendContextBindings(&context, environment.bindings);
	return environment;
}

void populateTemplateInstantiationContext(TemplateInstantiationContext& context, std::span<const TemplateParameterNode> params,
	std::span<const TemplateTypeArg> args, const TemplateEnvironment* parent, TemplateSubstitutionFailurePolicy failure_policy) {
	context.template_parameters = params;
	context.template_arguments = args;
	populateTemplateEnvironment(context.environment, params, args, parent);
	context.pack_state.clear();
	context.failure_policy = failure_policy;

	for (const TemplateBinding& binding : context.environment.bindings) {
		if (!binding.is_pack) {
			continue;
		}
		TemplatePackExpansionState pack_state;
		pack_state.pack_name = binding.name;
		pack_state.element_count = binding.args.size();
		pack_state.expanding = true;
		context.pack_state.push_back(pack_state);
	}
}

TemplateInstantiationContext buildTemplateInstantiationContext(std::span<const TemplateParameterNode> params,
	std::span<const TemplateTypeArg> args, const TemplateEnvironment* parent, TemplateSubstitutionFailurePolicy failure_policy) {
	TemplateInstantiationContext context;
	populateTemplateInstantiationContext(context, params, args, parent, failure_policy);
	return context;
}

std::optional<TemplateTypeArg> resolveContextBinding(
	StringHandle target_name,
	const TemplateEnvironment& environment) {
	std::unordered_set<StringHandle, StringHandleHash> resolution_stack;
	auto resolve_binding = [&](auto&& self, StringHandle current_name) -> std::optional<TemplateTypeArg> {
		if (!current_name.isValid()) {
			return std::nullopt;
		}
		if (!resolution_stack.insert(current_name).second) {
			return std::nullopt;
		}

		const TemplateTypeArg* bound_arg = environment.findOne(current_name);
		if (bound_arg == nullptr ||
			bound_arg->is_value ||
			bound_arg->is_template_template_arg) {
			resolution_stack.erase(current_name);
			return std::nullopt;
		}
		if (!bound_arg->is_dependent &&
			bound_arg->type_index.is_valid() &&
			typeIndexContainsDependentPlaceholder(bound_arg->type_index)) {
			if (const TypeInfo* dependent_type_info = tryGetTypeInfo(bound_arg->type_index);
				dependent_type_info != nullptr &&
				dependent_type_info->name().isValid() &&
				dependent_type_info->name() != current_name) {
				auto rebound = self(self, dependent_type_info->name());
				if (rebound.has_value()) {
					TemplateTypeArg resolved = rebindDependentTemplateTypeArg(*rebound, *bound_arg);
					resolution_stack.erase(current_name);
					return resolved;
				}
			}
		}
		if (!bound_arg->is_dependent) {
			TemplateTypeArg resolved = *bound_arg;
			resolution_stack.erase(current_name);
			return resolved;
		}
		if (!bound_arg->dependent_name.isValid() ||
			bound_arg->dependent_name == current_name) {
			resolution_stack.erase(current_name);
			return std::nullopt;
		}

		auto rebound = self(self, bound_arg->dependent_name);
		if (!rebound.has_value()) {
			resolution_stack.erase(current_name);
			return std::nullopt;
		}
		TemplateTypeArg resolved = rebindDependentTemplateTypeArg(*rebound, *bound_arg);
		resolution_stack.erase(current_name);
		return resolved;
	};

	return resolve_binding(resolve_binding, target_name);
}
