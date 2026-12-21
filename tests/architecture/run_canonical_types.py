"""Build the native canonical type regression; --mutations checks broken copies.

Run from any directory with Python and Visual Studio's clang-cl (Windows, found
through vswhere rather than PATH) or clang++ (Unix). Outputs stay in
x64/canonical-types. This is a host architecture test, not input to FlashCpp's
source-language test runner.
"""

import argparse
import concurrent.futures
import os
import pathlib
import re
import subprocess
import sys
import threading

from host_compiler import windows_clang_cl


ROOT = pathlib.Path(__file__).resolve().parents[2]
SOURCE = ROOT / "tests/architecture/canonical_types_ret0.cpp"
HEADER = ROOT / "src/CanonicalTypes.h"
IMPL = ROOT / "src/CanonicalTypes.cpp"
OUTPUT = ROOT / "x64/canonical-types"


def read_text(path):
    # Windows defaults to the ANSI code page; source and mutation anchors are UTF-8.
    return path.read_text(encoding="utf-8")


def write_text(path, text):
    path.write_text(text, encoding="utf-8")


# Keep transitive quoted includes in the same overlay: otherwise #pragma once
# cannot prevent duplicate definitions from the copied and src/ header paths.
# Files copied into every mutation directory. The list is also what decides
# whether a translation unit can reuse the pristine object: a mutation that
# leaves a TU's inputs byte-identical cannot change that TU's object.
PROJECT_FILES = ("CanonicalTypes.h", "CanonicalTypes.cpp", "CanonicalTypeAdapter.h",
                 "CanonicalDefaultFacts.h", "CanonicalShapeQueries.h", "CanonicalTypeIdentityShape.h",
                 "ArenaAccounting.h", "TemplateDeclTable.h", "FrontendContext.h", "ArenaDomains.h",
                 "DeclarationBuilder.h")
# The regression source includes the adapter and template tables; the
# implementation only includes CanonicalTypes.h (which pulls ArenaAccounting.h).
TEST_TU_INPUTS = ("CanonicalTypes.h", "CanonicalTypeAdapter.h", "CanonicalDefaultFacts.h",
                  "CanonicalShapeQueries.h", "CanonicalTypeIdentityShape.h", "ArenaAccounting.h",
                  "TemplateDeclTable.h", "FrontendContext.h", "ArenaDomains.h", "DeclarationBuilder.h")
IMPL_TU_INPUTS = ("CanonicalTypes.h", "CanonicalTypes.cpp", "ArenaAccounting.h")
OBJECT_SUFFIX = ".obj" if sys.platform == "win32" else ".o"

PRINT_LOCK = threading.Lock()


def deindent(text):
    """Remove one leading tab per line, matching the header-to-cpp move."""
    return "\n".join(line[1:] if line.startswith("\t") else line for line in text.split("\n"))


def function_body(text, signature):
    """Return one function from its signature through its matching closing brace.

    Slicing to end of file would also capture any function appended later, and
    counting literal occurrences in that tail breaks on harmless refactors.
    """
    start = text.index(signature)
    index = text.index("{", start)
    depth = 0
    quote = None
    while index < len(text):
        char = text[index]
        if quote is not None:
            if char == "\\":
                index += 2
                continue
            if char == quote:
                quote = None
        elif char in ('"', "'"):
            quote = char
        elif char == "{":
            depth += 1
        elif char == "}":
            depth -= 1
            if depth == 0:
                return text[start:index + 1]
        index += 1
    raise RuntimeError("unterminated function body: " + signature)


def split_call_arguments(text, start):
    """Arguments of the call whose name ends just before start's '('."""
    index = text.index("(", start)
    depth = 0
    arguments = []
    current = []
    while index < len(text):
        char = text[index]
        if char == "(":
            depth += 1
            if depth == 1:
                index += 1
                continue
        elif char == ")":
            depth -= 1
            if depth == 0:
                arguments.append("".join(current).strip())
                break
        elif char == "," and depth == 1:
            arguments.append("".join(current).strip())
            current = []
            index += 1
            continue
        current.append(char)
        index += 1
    return arguments


def check_guards():
    for source in (HEADER, IMPL):
        code = re.sub(r"//[^\n]*", "", read_text(source))
        for forbidden in ("StringHandle", "TypeIndex", "Parser", "matches_signature",
                          "TypeSpecifierNode", "TelemetryTypeId"):
            if re.search(r"\b" + forbidden + r"\b", code):
                raise RuntimeError("canonical identity dependency in " + source.name + ": " + forbidden)
    for name in ("FlashCpp.vcxproj", "FlashCppMSVC.vcxproj"):
        project = read_text(ROOT / name)
        for header in ("CanonicalTypes.h", "TypeQualifiers.h", "CanonicalTypeAdapter.h",
                       "CanonicalTypeTraits.h", "ArenaAccounting.h"):
            if 'Include="src\\' + header + '"' not in project:
                raise RuntimeError("missing project registration: " + header)
        if 'Include="src\\CanonicalTypes.cpp"' not in project:
            raise RuntimeError("missing project registration: CanonicalTypes.cpp")
    adapter = re.sub(r"//[^\n]*", "", read_text(ROOT / "src/CanonicalTypeAdapter.h"))
    for forbidden in ("StringTable", "gTypeInfo", "matches_signature", "Parser"):
        if re.search(r"\b" + forbidden + r"\b", adapter):
            raise RuntimeError("adapter identity dependency: " + forbidden)
    # Re-projecting source identity here loses the destination of a flattened null.
    for file, functions in (
        ("CanonicalTypeAdapter.h", ("tryImportClassScalarValue", "tryImportCanonicalTemplateArgInfoValue")),
        ("TemplateEnvironment.cpp", ("tryImportClassScalarValue", "tryConvertClassTemplateValue")),
        ("Parser_Templates_Inst_Substitution.cpp", ("Parser::buildDependentAliasTemplateTypeSpecifier",)),
        ("Parser_TypeSpecifiers.cpp", ("collectClassTemplateArgSpecs",)),
        ("ParserTemplateClassShared.h", ("tryStampMaterializedClassTemplateType", "tryRestampPatternNonTypeArgsFromTypeInfo")),
    ):
        source = re.sub(r"//[^\n]*", "", read_text(ROOT / "src" / file))
        for function in functions:
            start = source.index(function + "(")
            body = source[start:source.index("\n}", start)]
            if file == "CanonicalTypeAdapter.h" and re.search(r"\btryImportCanonicalIntegralValue\b|\bargument\.(?:type_index|intValue|value)\b", body):
                raise RuntimeError(f"{function} reconstructs a stored class value from its integral projection")
            if re.search(r"\btryImportCanonicalValue\s*\(", body):
                raise RuntimeError(f"{file}: {function} bypasses converted class arguments")
    # Resolve once before cache lookup. Defaults, partial selection and owner
    # publication must all use that declaration, even for colliding member names.
    instantiation = read_text(ROOT / "src/Parser_Templates_Inst_ClassTemplate.cpp")
    start = instantiation.index("Parser::try_instantiate_class_template_body(")
    body = instantiation[start:instantiation.index("\n}", start)]
    if re.search(r"gTemplateRegistry\.lookupTemplate\(\s*template_name\s*\)", body):
        raise RuntimeError("class binding looks up the primary again by spelling")
    # A full specialization is stamped, argument-bound and published from one
    # namespace-resolved primary. The flat unqualified lookup is only a fallback.
    parser_class = read_text(ROOT / "src/Parser_Templates_Class.cpp")
    start = parser_class.index("const QualifiedIdentifier specialization_qi =")
    body = parser_class[start:parser_class.index("// Check for out-of-line member class definition", start)]
    if "findPrimaryForSpecializationIdentity(specialization_qi)" not in body or "findPrimaryClassTemplateForStamping" not in body:
        raise RuntimeError("full specialization stamping must resolve the namespace primary first")
    if parser_class.count("registerExactClassSpecializationWithIdentity(requireFrontendContext(), specialization_qi, primary,") != 2:
        raise RuntimeError("specialization publication must reuse the primary resolved for stamping")
    helper = read_text(ROOT / "src/ParserTemplateClassShared.h")
    start = helper.index("inline void registerExactClassSpecializationWithIdentity(")
    body = helper[start:helper.index("\n}", start)]
    reader_source = re.sub(r"//[^\n]*", "", read_text(ROOT / "src/Parser_Templates_Class.cpp"))
    reader_start = reader_source.index("std::optional<ASTNode> lookupExactClassSpecializationForReader(")
    reader_body = reader_source[reader_start:reader_source.index("\n}", reader_start)]
    if ("findClassTemplatePatternBySpelling" not in reader_body or
            "lookupExactClassSpecializationByIdentity" not in reader_body or
            re.search(r"StringHandle|TypeIndex|valueIdentity|\$hash", reader_body)):
        raise RuntimeError("spelling-only exact lookup must rebuild the context-owned key from the resolved primary")
    for spelling_reader in ("ConstExprEvaluator_MemberAccess.cpp", "Parser.h", "Parser_Templates_Function.cpp",
                            "Parser_Templates_Inst_Substitution.cpp", "Parser_Templates_Inst_ClassTemplate.cpp",
                            "SemanticAnalysis.cpp"):
        source_code = re.sub(r"//[^\n]*", "", read_text(ROOT / "src" / spelling_reader))
        if "gTemplateRegistry.lookupExactSpecialization" in source_code:
            raise RuntimeError("spelling-only reader bypasses the context-owned exact lookup: " + spelling_reader)
    if "gTemplateRegistry.registerSpecialization" not in body or "publishExactClassSpecializationIdentity" not in body:
        raise RuntimeError("exact specialization registration and identity publication must share one helper")
    if (body.count("gTemplateRegistry.registerSpecialization") != 1 or
            "if (!publishExactClassSpecializationIdentity(context, primary, arguments, TypeId{}, declaration)) {" not in body or
            body.index("if (!publishExactClassSpecializationIdentity") > body.index("gTemplateRegistry.registerSpecialization")):
        raise RuntimeError("a keyable exact specialization must not write a flat mirror")
    # Global-namespace primaries are published under the global namespace owner;
    # skipping them leaves global exact specializations out of the identity registry.
    start = parser_class.index("const TemplateClassDeclarationNode* Parser::findPrimaryForSpecializationIdentity(")
    body = parser_class[start:parser_class.index("\n}", start)]
    if "findPrimaryClassTemplate(" not in body or "ownerIdFromNamespaceHandle(" not in body:
        raise RuntimeError("global-namespace specialization identity must use the published primary")
    specifiers = read_text(ROOT / "src/Parser_TypeSpecifiers.cpp")
    start = specifiers.index("const StringHandle primary_template_handle =")
    placeholder = specifiers[start:specifiers.index("type_info.setTemplateInstantiationInfo(", start)]
    if "collectBoundClassArguments(" not in placeholder or "findClassTemplatePatternBySpelling(" in placeholder:
        raise RuntimeError("dependent class placeholders must bind against the primary already used for defaults")
    normalization = read_text(ROOT / "src/Parser_Templates_Params.cpp")
    start = normalization.index("const auto normalize_integral_argument =")
    body = normalization[start:normalization.index("\n\t};", start)]
    if re.search(r"\bnormalizeClassIntegralArgument\s*\(", body) is None:
        raise RuntimeError("integral normalization must use the shared destination conversion")
    # Item 5: one canonical specialization key from converted values. Neither
    # the raw projection nor a spelling may re-enter the key or its cache.
    shared = read_text(ROOT / "src/ParserTemplateClassShared.h")
    start = shared.index("inline std::optional<TypeId> tryBuildCanonicalClassSpecializationKey(")
    body = shared[start:shared.index("\n}", start)]
    if "tryImportClassScalarValue" not in body or re.search(r"\bvalueIdentity\s*\(|\bmakeInstantiationKey\s*\(", body):
        raise RuntimeError("canonical specialization key bypasses converted class arguments")
    shared_clean = re.sub(r"//[^\n]*", "", read_text(ROOT / "src/ParserTemplateClassShared.h"))
    resolver_start = shared_clean.index("inline std::optional<PublishedTemplateArgumentIdentity> tryResolvePublishedTemplateArgumentIdentity(")
    resolver_body = shared_clean[resolver_start:shared_clean.index("\n}", resolver_start)]
    if "gTemplateRegistry" in resolver_body or "lookupTemplate(" in resolver_body:
        raise RuntimeError("template-template argument resolution must not use spelling-keyed registry lookup")
    for required in ("tryResolvePublishedOwnerPathFromGlobal(", "tryFindPublishedMemberTemplate(",
                     "tryGetPublishedOwnerIdFromClassDeclaration("):
        if required not in resolver_body:
            raise RuntimeError("template-template argument resolution lost published owner resolution: " + required)
    owner_path_start = shared_clean.index("inline std::optional<PublishedOwnerPathResolution> tryResolvePublishedOwnerPathFromGlobal(")
    owner_path_body = shared_clean[owner_path_start:shared_clean.index("\n}", owner_path_start)]
    for required in ("publishedNamespaceVisibleFrom(", "gNamespaceRegistry.isDeclared(", "findTypeByName("):
        if required not in owner_path_body:
            raise RuntimeError("global owner path resolution lost published namespace/class identity checks: " + required)
    if "findTypeByName(component" in owner_path_body:
        raise RuntimeError("global owner path resolution must not fall back to a simple-name type lookup")
    hierarchy_start = shared_clean.index("inline std::optional<PublishedMemberTemplateMatch> tryFindPublishedMemberTemplateInClassHierarchy(")
    hierarchy_body = shared_clean[hierarchy_start:shared_clean.index("\n}", hierarchy_start)]
    for required in ("tryResolvePublishedBaseDeclaration(", "findPrimaryClassTemplate(", "findPrimaryAliasTemplate(",
                     "verifyPublishedPrimaryClassTemplateDecl(", "verifyPublishedPrimaryAliasTemplateDecl("):
        if required not in hierarchy_body:
            raise RuntimeError("published member-template hierarchy lookup lost identity resolution: " + required)
    if "findTypeByName(" in hierarchy_body or "base.name" in hierarchy_body:
        raise RuntimeError("published member-template hierarchy lookup must keep base traversal identity-based")
    base_start = shared_clean.index("inline const StructDeclarationNode* tryResolvePublishedBaseDeclaration(")
    base_body = shared_clean[base_start:shared_clean.index("\n}", base_start)]
    if "base.type_index" not in base_body or "findTypeByName(" in base_body or "base.name" in base_body:
        raise RuntimeError("published base declaration resolution must use TypeIndex only")
    alias_head_start = shared_clean.index("inline std::optional<AliasTargetTemplateHeadBinding> tryResolveAliasTargetTemplateHeadBinding(")
    alias_head_body = shared_clean[alias_head_start:shared_clean.index("\n}", alias_head_start)]
    for required in ("template_name_handle", "template_decl_id", "TemplateParameterKind::Template"):
        if required not in alias_head_body:
            raise RuntimeError("alias template-template head binding lost published hint propagation: " + required)
    substitution_source = re.sub(r"//[^\n]*", "", read_text(ROOT / "src/ExpressionSubstitutor.cpp"))
    target_start = substitution_source.index("std::optional<ExpressionSubstitutor::SubstitutionTemplateTarget> "
                                              "ExpressionSubstitutor::resolveSubstitutionTemplateTarget(")
    target_body = substitution_source[target_start:substitution_source.index("\n}", target_start)]
    if "template_decl_id" not in target_body or "template_name_handle" not in target_body:
        raise RuntimeError("expression substitution target resolution lost published template-template hints")
    materialize_start = substitution_source.index("Parser::AliasTemplateMaterializationResult "
                                                   "ExpressionSubstitutor::materializeTemplateInstantiationForSubstitution(")
    materialize_body = substitution_source[materialize_start:substitution_source.index("\n}", materialize_start)]
    if "materializePublishedTemplateInstantiationForLookup(" not in materialize_body:
        raise RuntimeError("expression substitution materialization must use published TTP hints")
    alias_materialize_start = substitution_source.index("Parser::AliasTemplateMaterializationResult "
                                                         "ExpressionSubstitutor::materializeAliasTemplateInstantiationForSubstitution(")
    alias_materialize_body = substitution_source[alias_materialize_start:substitution_source.index("\n}", alias_materialize_start)]
    if "materializePublishedTemplateInstantiationForLookup(" not in alias_materialize_body:
        raise RuntimeError("alias expression substitution materialization must use published TTP hints")
    if "subst.template_decl_id" not in substitution_source:
        raise RuntimeError("type substitution lost template-template declaration hints")
    inst_substitution_source = re.sub(r"//[^\n]*", "", read_text(ROOT / "src/Parser_Templates_Inst_Substitution.cpp"))
    alias_start = inst_substitution_source.index(
        "Parser::AliasTemplateMaterializationResult Parser::materializeAliasTemplateInstantiation(")
    alias_end = inst_substitution_source.index(
        "Parser::AliasTemplateMaterializationResult Parser::materializeTemplateInstantiationForLookup(", alias_start)
    alias_body = inst_substitution_source[alias_start:alias_end]
    if ("tryResolveAliasTargetTemplateHeadBinding(" not in alias_body or
            "materializePublishedTemplateInstantiationForLookup(" not in alias_body):
        raise RuntimeError("alias materialization must resolve and use published template-template head hints")
    qual_lookup_source = re.sub(r"//[^\n]*", "", read_text(ROOT / "src/Parser_Expr_QualLookup.cpp"))
    sub_param_signature = (
        "TypeIndex Parser::substitute_template_parameter(const TypeSpecifierNode& original_type, "
        "std::span<const TemplateParameterNode> template_params,\n"
        "\tstd::span<const TemplateTypeArg> template_args, bool expand_direct_type_packs) {")
    sub_param_start = qual_lookup_source.index(sub_param_signature)
    sub_param_body = qual_lookup_source[sub_param_start:qual_lookup_source.index("\n}", sub_param_start)]
    if "published_template_lookup_override_" not in sub_param_body or "template_arg.template_decl_id" not in sub_param_body:
        raise RuntimeError("qualified member type substitution must use published template-template hints")
    alias_source = re.sub(r"//[^\n]*", "", read_text(ROOT / "src/Parser_TypeSpecifiers.cpp"))
    alias_classification_start = alias_source.index("const TemplateAliasNode& alias_node = alias_opt->as<TemplateAliasNode>();")
    alias_classification_body = alias_source[alias_classification_start:alias_source.index("const AliasTemplateArity arity", alias_classification_start)]
    if ("needs_template_template_classification" not in alias_classification_body or
            "classifyExplicitTemplateArgumentsAgainstParameters(" not in alias_classification_body):
        raise RuntimeError("unqualified alias template-template arguments must be classified against alias parameters")
    class_inst_source = re.sub(r"//[^\n]*", "", read_text(ROOT / "src/Parser_Templates_Inst_ClassTemplate.cpp"))
    dependency_start = class_inst_source.index("auto template_arg_is_unresolved = [](const TemplateTypeArg& arg) {")
    dependency_body = class_inst_source[dependency_start:class_inst_source.index("\n\t};", dependency_start)]
    if "tryResolveConcreteTemplateTemplateArgument(arg)" not in dependency_body or "lookup_alias_template(" not in dependency_body:
        raise RuntimeError("template-template dependency checks must use published hints and alias templates")
    params_source = re.sub(r"//[^\n]*", "", read_text(ROOT / "src/Parser_Templates_Params.cpp"))
    helper_signatures = (
        "Parser::tryResolvePublishedTemplateTemplateArgumentInScope(",
        "Parser::tryConsumePublishedTemplateTemplateArgumentName(",
        "Parser::tryParsePublishedTemplateTemplateArgument(",
    )
    helper_bodies = {}
    for signature in helper_signatures:
        helper_start = params_source.index(signature)
        helper_body = params_source[helper_start:params_source.index("\n}", helper_start)]
        helper_bodies[signature] = helper_body
        if re.search(r"gTemplateRegistry|lookupTemplate\(|isClassTemplate\(|lookup_alias_template\(", helper_body):
            raise RuntimeError("template-template argument candidate selection must use published identity: " + signature)
    scope_body = helper_bodies[helper_signatures[0]]
    for required in ("member_function_context_stack_", "struct_parsing_context_stack_", "findPrimaryClassTemplate(",
                     "findPrimaryAliasTemplate(", "tryResolvePublishedTemplateArgumentDecl(",
                     "verifyPublishedPrimaryClassTemplateDecl(", "verifyPublishedPrimaryAliasTemplateDecl("):
        if required not in scope_body:
            raise RuntimeError("template-template argument candidate selection lost ordinary scope/published lookup: " + required)
    consume_body = helper_bodies[helper_signatures[1]]
    if consume_body.count("restoreAndDiscardTokenPosition(") < 5 or "restore_token_position(" in consume_body:
        raise RuntimeError("template-template argument probe failure paths must restore and discard checkpoints")
    specifiers_source = re.sub(r"//[^\n]*", "", read_text(ROOT / "src/Parser_TypeSpecifiers.cpp"))
    collect_body = function_body(specifiers_source, "std::optional<ClassTemplateArgSpecs> collectClassTemplateArgSpecs(")
    collect_normalized = re.sub(r"\s+", " ", collect_body)
    ordered_tokens = (
        "if (collected_dependent_template_arg) { continue; }",
        "if (arg.is_dependent) { return std::nullopt; }",
        "tryResolveConcreteTemplateTemplateArgument(arg)",
    )
    last_index = -1
    for token in ordered_tokens:
        token_index = collect_normalized.find(token)
        if token_index < 0 or token_index <= last_index:
            raise RuntimeError("class-template stamping must fail closed on unmatched dependent template-template arguments: " + token)
        last_index = token_index
    instantiation = read_text(ROOT / "src/Parser_Templates_Inst_ClassTemplate.cpp")
    start = instantiation.index("const std::optional<TypeId> specialization_key = tryBuildCanonicalClassSpecializationKey(")
    body = instantiation[start:instantiation.index("canonical_transaction.commit();", start)]
    if re.search(r"\bvalueIdentity\s*\(|argument\.template_name_handle|\bmakeInstantiationKey\s*\(", body):
        raise RuntimeError("class instantiation cache rebuilds identity from projections")
    # A canonical miss must stay a miss even when the flat registry has an entry.
    helper = re.sub(r"//[^\n]*", "", read_text(ROOT / "src/ParserTemplateClassShared.h"))
    start = helper.index("inline std::optional<TypeId> tryClassInstantiationIdentity(")
    key_body = helper[start:helper.index("\n}", start)]
    for required in ("std::none_of", "templateTypeArgHasUnkeyableDeclarator", "!canonical_args_keyable",
                     "bindClassTemplateValues", "tryBuildRequestClassSpecializationKeyWithOwner"):
        if required not in key_body:
            raise RuntimeError("class cache key lost its eligibility or conversion check: " + required)
    if re.search(r"StringHandle|TypeIndex|valueIdentity|\$hash|raw_pointer|makeInstantiationKey", key_body):
        raise RuntimeError("canonical instantiation identity must be built from the published primary and converted arguments")
    start = helper.index("struct ClassInstantiationCache {")
    routing = helper[start:helper.index("\n};", start)]
    if not re.search(r"if \(identity\) \{\s*return [^\n]+\.findInstantiation\(\*identity\);", routing):
        raise RuntimeError("a canonical cache miss must bypass the flat registry")
    if not re.search(r"if \(identity\) \{\s*[^\n]+\.publishInstantiation\(\*identity, node, type\);\s*return;", routing):
        raise RuntimeError("canonical instantiations must bypass flat publication")
    if "tryImportShallowSpecializationIdentity(table, candidate) == identity" not in routing:
        raise RuntimeError("generated names cannot prove specialization identity")
    if "if (!publishedClassTemplatePrimary(candidate)) {" not in routing:
        raise RuntimeError("an identity-less generated-name row cannot reject a canonical request")
    if (instantiation.count("gTemplateRegistry.getInstantiation(") != 1 or
            "Parser::reuseFlatCachedClassTemplateInstantiation(" not in instantiation or
            instantiation.count("publish_cached(instantiated_struct, class_result_type)") != 2):
        raise RuntimeError("primary and partial instantiations must share the cache policy")
    start = helper.index("inline bool templateTypeArgHasUnkeyableDeclarator(")
    body = helper[start:helper.index("\n}", start)]
    if "argument.pointer_cv_qualifiers.size() > argument.pointer_depth" not in body:
        raise RuntimeError("class cache must reject pointer qualifiers without a corresponding level")
    for field in ("ref_qualifier", "is_array", "pointee_array_declarator",
                  "ordered_declarator", "member_pointer_kind", "cv_qualifier", "hasFunctionSignature"):
        if field not in body:
            raise RuntimeError("unkeyable declarator guard lost a structural field: " + field)
    # Item 5 gate: a flat selection is accepted only on canonical identity. A
    # spelling, a flat projection or an unconditional accept must not re-enter.
    gate = read_text(ROOT / "src/ParserTemplateClassShared.h")
    start = gate.index("inline bool specializationSelectionAllowedByCanonicalIdentity(")
    body = gate[start:gate.index("\n}", start)]
    if "canonicalSpecializationOwnerShapeAllows" not in body or re.search(r"StringHandle|valueIdentity|TypeIndex|template_name", body):
        raise RuntimeError("exact selection gate must compare canonical specialization ids and owner shape")
    if "return canonicalSpecializationOwnerShapeAllows(table, request_key, *declaration_key);" not in body:
        raise RuntimeError("exact selection gate must delegate the decision to the canonical owner-shape comparison")
    start = gate.index("inline bool exactSpecializationSelectionAllowedByCanonicalIdentity(")
    body = gate[start:gate.index("\n}", start)]
    if "tryBuildRequestClassSpecializationKey" not in body or "specializationSelectionAllowedByCanonicalIdentity" not in body:
        raise RuntimeError("combined exact gate must build the request key and apply the canonical selection gate")
    if "return specializationSelectionAllowedByCanonicalIdentity(table, request_key.value_or(TypeId{}), selected);" not in body:
        raise RuntimeError("combined exact gate must pass the built request key to the selection gate")
    start = gate.index("inline bool specializationPatternMatchesCanonicalPrimary(")
    body = gate[start:gate.index("\n}", start)]
    if "template_decl_id()" not in body or re.search(r"StringHandle|valueIdentity|TypeIndex", body):
        raise RuntimeError("pattern selection gate must compare published primary ids")
    if "return pattern_primary == request_primary->template_decl_id();" not in body:
        raise RuntimeError("pattern selection gate must decide on the published primary ids")
    if "partial_specialization_environment()" not in body or "classPartialEnvironmentPrimary" not in body:
        raise RuntimeError("partial selection gate must recover the primary from the published partial environment")
    # A gated-out flat match must be replaced by the context-owned identity lookup.
    start = gate.index("inline std::optional<ASTNode> lookupGatedExactClassSpecialization(")
    body = gate[start:gate.index("\n}", start)]
    if "lookupExactClassSpecializationByIdentity" not in body:
        raise RuntimeError("gated exact lookup must restore a rejected flat match from the identity registry")
    if body.index("lookupExactClassSpecializationByIdentity") > body.index("gTemplateRegistry.lookupExactSpecialization"):
        raise RuntimeError("identity-keyed lookup must be authoritative before the flat specialization map is read")
    # The identity fallback and its publication must key on a canonical TypeId
    # built from the published primary and converted arguments. A spelling, a
    # generated `$hash` name, a flat TypeIndex projection or an AST address must
    # not re-enter as a replacement lookup key.
    code = re.sub(r"//[^\n]*", "", gate)
    for function in ("tryBuildRequestClassSpecializationKeyWithOwner", "publishExactClassSpecializationIdentity",
                     "lookupExactClassSpecializationByIdentity"):
        start = code.index(function + "(")
        body = code[start:code.index("\n}", start)]
        if re.search(r"StringHandle|valueIdentity|TypeIndex|template_name|\$hash|raw_pointer", body):
            raise RuntimeError("specialization identity lookup must use canonical ids: " + function)
    registry = re.sub(r"//[^\n]*", "", read_text(ROOT / "src/FrontendContext.h"))
    start = registry.index("class ContextSpecializationRegistry {")
    body = registry[start:registry.index("\n};", start)]
    if "TypeId key" not in body or re.search(r"StringHandle|raw_pointer|\$hash", body):
        raise RuntimeError("context specialization registry must key by canonical TypeId")
    # Both maps are keyed by the canonical TypeId's numeric value. A TypeIndex is
    # only a stored result of an instantiation, never a lookup or key component.
    maps_keyed_by_id = ("std::unordered_map<uint32_t, ASTNode>" in body and
                        "std::unordered_map<uint32_t, CachedInstantiation>" in body)
    if re.search(r"unordered_map<\s*(?!uint32_t)", body) or not maps_keyed_by_id:
        raise RuntimeError("context specialization registry maps must be keyed by the canonical TypeId value")
    if re.search(r"findInstantiation\([^)]*TypeIndex|publishInstantiation\([^,]+,[^,]+,[^)]*TypeIndex\s+key", body):
        raise RuntimeError("instantiation identity must not be keyed by a flattened TypeIndex")
    # In-flight cycle state follows the same identity rule: the canonical set is
    # keyed by the canonical TypeId value. Requests that cannot publish identity
    # use a flat-key set that is still owned by the context, so no spelling or
    # TypeIndex projection reaches process-global storage. Both sets are journaled
    # through one transaction mark with the same depth/generation rule.
    if ("bool beginInstantiation(TypeId key)" not in body or
            "std::unordered_set<uint32_t> in_flight_" not in body or
            "bool beginFlatInstantiation(" not in body or
            "std::unordered_set<FlashCpp::FlatClassTemplateCycleKey, FlashCpp::FlatClassTemplateCycleKeyHash> flat_in_flight_" not in body or
            "size_t flat_journal_size = 0;" not in body or
            re.search(r"unordered_set<\s*(?!uint32_t|FlashCpp::FlatClassTemplateCycleKey)", body)):
        raise RuntimeError("context in-flight cycle state must be canonical-keyed, with flat keys confined to the context")
    for source in (ROOT / "src").rglob("*"):
        if source.suffix in (".cpp", ".h", ".hpp"):
            source_code = re.sub(r"//[^\n]*", "", read_text(source))
            if re.search(r"\bgInstantiationQueue\b|\bclass\s+InstantiationQueue\b|#include\s+\"InstantiationQueue\.h\"", source_code):
                raise RuntimeError("process-global InstantiationQueue compatibility path was reintroduced: " + source.name)
    for project in ("FlashCpp.vcxproj", "FlashCppMSVC.vcxproj"):
        if 'src\\InstantiationQueue.h' in read_text(ROOT / project):
            raise RuntimeError("retired InstantiationQueue.h is still registered in " + project)
    inst_fn = re.sub(r"//[^\n]*", "", instantiation)
    fn_body = function_body(inst_fn, "Parser::try_instantiate_class_template_body(")
    if ("ScopedClassTemplateInstantiationCycle cycle_guard(cache.identity" not in fn_body or
            "if (!cycle_guard.active())" not in fn_body or
            "makeFlatClassTemplateCycleKey(template_name, lookup_args)" not in fn_body or
            "cycle_guard.markComplete(" in fn_body or
            "gInstantiationQueue" in fn_body):
        raise RuntimeError("class-template cycle/completion state must be context-owned")
    if "if (!cache.identity) {" not in fn_body:
        raise RuntimeError("flat instantiation cache must be unreachable for identity-keyable requests")
    decls = read_text(ROOT / "src/TemplateDeclTable.h")
    start = decls.index("std::optional<TemplateDeclId> classPartialEnvironmentPrimary(")
    body = decls[start:decls.index("\n\t}", start)]
    if "ClassPartialEnvironment" not in body or "templateDeclFromOwnerId" not in body:
        raise RuntimeError("partial environment primary must come from published declaration identity")
    # Boundary-6 generated-name retirement: a namespace-owned full
    # specialization whose spelling collides with a distinct primary must derive
    # its generated label from the resolved primary's qualified spelling. The
    # label stays non-authoritative; the canonical identity still decides.
    spec_source = read_text(ROOT / "src/Parser_Templates_Class.cpp")
    if ("get_namespace_qualified_specialization_name" not in spec_source or
            spec_source.count("auto instantiated_name = specialization_instance_name();") != 2 or
            "hasConflictingPrimaryClassTemplate(" not in spec_source or
            "specialization_qi.identifier_handle, primary->template_decl_id()" not in spec_source):
        raise RuntimeError("full specialization label must qualify on a same-name primary conflict")
    stem_source = re.sub(r"//[^\n]*", "", read_text(ROOT / "src/Parser_Templates_Inst_Substitution.cpp"))
    helper_start = stem_source.index("std::string_view Parser::get_namespace_qualified_specialization_name(")
    helper_body = stem_source[helper_start:stem_source.index("\n}", helper_start)]
    if re.search(r"\bfind\s*\(|lookup|\$hash", helper_body):
        raise RuntimeError("namespace-qualified generated label must not be recovered by spelling lookup")
    # The type-map upgrade decision still compares published specialization
    # identity; an identity-less generated-name row stays a compatibility case,
    # never an authority that can override a canonical request.
    cache_header = read_text(ROOT / "src/ParserTemplateClassShared.h")
    start = cache_header.index("bool matches(const TypeInfo& candidate) const {")
    body = cache_header[start:cache_header.index("\n\t}", start)]
    if ("tryImportShallowSpecializationIdentity(table, candidate) == identity" not in body or
            "tryGetPublishedSpecializationIdentity(table, *declaration) == identity" not in body or
            "!publishedClassTemplatePrimary(candidate)" not in body):
        raise RuntimeError("generated-name upgrade must stay gated on canonical specialization identity")
    # The reversed-order source regression must keep its non-vacuous shape:
    # identical spelling and arguments across two namespaces, with a recorded
    # mutation contract. Coverage-only variants that vary the argument or the
    # spelling would hide the collision this guard protects.
    collision_test = read_text(ROOT / "tests/test_specialization_generated_name_namespace_collision_ret0.cpp")
    if ("NON-VACUITY" not in collision_test or
            "one::Local<int>" not in collision_test or
            "two::Local<int>" not in collision_test or
            "one_repeat_int" not in collision_test):
        raise RuntimeError("generated-name collision regression lost its non-vacuous shape")
    # Boundary-6 member generated-name retirement. A member template
    # declared inside a concrete class-template specialization is a distinct
    # primary: OwnerId cannot carry a specialization TypeId, so the declaration
    # table conflates it with the same member name in another specialization.
    # The generated label must keep the owner qualification for those owners so
    # two member-owned specializations cannot share one type-map row; canonical
    # identity decides lookup/selection/equality where keyable, and this label
    # only disambiguates the flat cache key for identity-less member requests.
    stem_source = re.sub(r"//[^\n]*", "", read_text(ROOT / "src/Parser_Templates_Inst_Substitution.cpp"))
    stem_body = function_body(stem_source, "Parser::getClassTemplateInstanceKeyStem(")
    if ("findTypeByName(owner_handle)" not in stem_body or
            "owner_type != nullptr && owner_type->isTemplateInstantiation()" not in stem_body or
            "find('$')" in stem_body or "find(\"$pattern" in stem_body):
        raise RuntimeError("member-owned generated labels must be qualified by a concrete specialization owner")
    # The member-owned source regression must keep its non-vacuous shape: the
    # same member spelling and argument shape in two enclosing specializations,
    # with distinct expected tags in both the static_assert and the runtime
    # check. A bypass that collapses those expectations is caught here.
    member_test = read_text(ROOT / "tests/test_member_owned_generated_name_identity_ret0.cpp")
    if ("NON-VACUITY" not in member_test or
            "Outer<1>::Inner<int>::tag" not in member_test or
            "Outer<2>::Inner<int>::tag" not in member_test or
            "first_owner == 11 && second_owner == 22" not in member_test or
            "first_owner != 11 || second_owner != 22" not in member_test):
        raise RuntimeError("member-owned generated-name regression lost its non-vacuous shape")
    # Boundary-6 dependent-owner identity: use-time generated-name validation
    # resolves the enclosing primary from the published declaration identity,
    # never by stripping a `$hash` suffix. A dependent placeholder has no
    # declaration node, so it stamps its primary on the TypeInfo row; the base
    # template name is qualified with the published declaration namespace so
    # same-named owners in different namespaces cannot share one member row.
    code = re.sub(r"//[^\n]*", "", instantiation)
    fn_body = function_body(code, "Parser::try_instantiate_class_template_body(")
    if "publishedOwnerClassTemplatePrimary(*owner_type_info)" not in fn_body:
        raise RuntimeError("use-time owner resolution must read the published primary")
    if "primaryClassTemplatePattern(owner_primary)" not in fn_body:
        raise RuntimeError("use-time owner resolution must recover the declared primary pattern")
    if "deferred_template_base_classes()" not in fn_body:
        raise RuntimeError("inherited member lookup must walk the declared primary's deferred bases")
    if "buildQualifiedIdentifier(base_ns, dtbs.base_template_name)" not in fn_body:
        raise RuntimeError("inherited member lookup must qualify the base with its declared namespace")
    owner_resolution = fn_body[fn_body.index("publishedOwnerClassTemplatePrimary(*owner_type_info)"):
                               fn_body.index("No primary class template found for")]
    if re.search(r"find\('\$'\)|\$hash|baseTemplateName\(\)", owner_resolution):
        raise RuntimeError("use-time owner resolution must not fall back to $hash stripping or an unqualified spelling")
    dependent_test = read_text(ROOT / "tests/test_dependent_owner_inherited_member_identity_ret0.cpp")
    if ("NON-VACUITY" not in dependent_test or
            "left::Derived<char>::value" not in dependent_test or
            "right::Derived<char>::value" not in dependent_test or
            "late::Derived<char>::value" not in dependent_test or
            "right_value == 214 && late_value == 314" not in dependent_test or
            "right_value != 214 || late_value != 314" not in dependent_test):
        raise RuntimeError("dependent-owner regression lost its namespace-collision shape")
    # Boundary-6 concrete-base retirement: an already-instantiated owner resolves
    # an inherited member template through the base specialization's published
    # primary TemplateDeclId -> OwnerId -> member TemplateDeclId. The earlier
    # StructTypeInfo::base_classes branch used an unqualified base spelling (or
    # an unqualified baseTemplateName) as the deciding lookup; neither may be
    # reintroduced. Generated names are labels, never the deciding key.
    concrete = re.sub(r"//[^\n]*", "", instantiation)
    fallback_start = concrete.index("if (size_t sep = template_name.rfind(\"::\")")
    fallback_end = concrete.index("No primary class template found for", fallback_start)
    concrete_start = concrete.index("const StringHandle member_handle = StringTable::getOrInternStringHandle(member_name);", fallback_start)
    concrete_end = concrete.index("const TemplateDeclId owner_primary =", concrete_start)
    if concrete_end > fallback_end:
        raise RuntimeError("concrete inherited member lookup moved out of the owner fallback")
    concrete_body = concrete[concrete_start:concrete_end]
    if "publishedInheritedMemberClassTemplate(" not in concrete_body:
        raise RuntimeError("concrete inherited member lookup must resolve through the published base primary")
    if ("primaryClassTemplatePattern(*member_primary)" not in concrete_body or
            "template_decl_id() != *member_primary" not in concrete_body or
            "owner_struct->base_classes" not in concrete_body):
        raise RuntimeError("concrete inherited member lookup must anchor the member on its published TemplateDeclId")
    if re.search(r"lookupTemplate\s*\(|baseTemplateName\s*\(|\.name\b|\$hash", concrete_body):
        raise RuntimeError("concrete inherited member lookup reintroduced a spelling or generated-name deciding key")
    # Token presence alone is not load-bearing: a bypass can keep every token and
    # still ignore the helper's result or short-circuit a validation. Assert the
    # whole decision sequence and that template_opt is assigned exactly once,
    # from the pattern validated against the published member id.
    wiring = (
        "const StringHandle member_handle = StringTable::getOrInternStringHandle(member_name);",
        "for (const BaseClassSpecifier& base_spec : owner_struct->base_classes) {",
        "const TypeInfo* base_type_info = tryGetTypeInfo(base_spec.type_index);",
        "const std::optional<TemplateDeclId> member_primary = publishedInheritedMemberClassTemplate(",
        "*base_type_info, member_handle);",
        "if (!member_primary.has_value()) {",
        "const std::optional<ASTNode> member_pattern =",
        "requireFrontendContext().templateDecls().primaryClassTemplatePattern(*member_primary);",
        "if (!member_pattern.has_value() || !member_pattern->is<TemplateClassDeclarationNode>()) {",
        "const TemplateClassDeclarationNode& member_decl = member_pattern->as<TemplateClassDeclarationNode>();",
        "if (!member_decl.has_template_decl_id() || member_decl.template_decl_id() != *member_primary) {",
        "template_opt = member_pattern;",
    )
    cursor = -1
    for token in wiring:
        found = concrete_body.find(token, cursor + 1)
        if found < 0:
            raise RuntimeError("concrete inherited member wiring missing or out of order: " + token)
        cursor = found
    if re.search(r"if\s*\(\s*(?:false|true)\b", concrete_body):
        raise RuntimeError("concrete inherited member validation must not be short-circuited")
    if len(re.findall(r"tryGetTypeInfo\s*\(", concrete_body)) != 1:
        raise RuntimeError("concrete inherited member must resolve exactly one base type info")
    assignments = re.findall(r"template_opt\s*=\s*([^;]+);", concrete_body)
    if assignments != ["member_pattern"]:
        raise RuntimeError("concrete inherited member must assign only the validated pattern: " + repr(assignments))
    if len(re.findall(r"member_primary\s*=", concrete_body)) != 1:
        raise RuntimeError("published member primary must not be replaced inside the decision")
    inventory = read_text(ROOT / "tests/migration_counters/inherited_member_spelling_baseline.txt")
    rows = [line.strip() for line in inventory.splitlines() if line.strip() and not line.startswith("#")]
    if len(rows) != 1 or not rows[0].isdigit():
        raise RuntimeError("malformed inherited-member spelling baseline")
    spelling_count = len(re.findall(r"lookupTemplate\s*\(|baseTemplateName\s*\(|\$hash|getStringView\s*\(\s*base_", concrete_body))
    if spelling_count > int(rows[0]):
        raise RuntimeError(f"inherited-member spelling deciding lookups regressed to {spelling_count}")
    print(f"inherited-member spelling inventory: {spelling_count} (baseline {rows[0]})")
    adapter = re.sub(r"//[^\n]*", "", read_text(ROOT / "src/CanonicalTypeAdapter.h"))
    helper_start = adapter.index("inline std::optional<TemplateDeclId> publishedInheritedMemberClassTemplate(")
    helper = adapter[helper_start:adapter.index("\n}", helper_start)]
    if ("publishedOwnerClassTemplatePrimary(base)" not in helper or
            "ownerIdFromTemplateDecl(base_primary)" not in helper or
            "findPrimaryClassTemplate(" not in helper or
            re.search(r"StringTable|gTypeInfo|raw_pointer|TypeIndex|\$hash", helper)):
        raise RuntimeError("inherited member helper must map a published base primary to a member TemplateDeclId")
    base_test = read_text(ROOT / "tests/test_inherited_base_member_identity_ret0.cpp")
    if ("NON-VACUITY" not in base_test or
            "left_base::Derived<char>::value" not in base_test or
            "right_base::Derived<char>::value" not in base_test or
            "late_base::Derived<long long>::value" not in base_test or
            "right_value == 204 && right_wide == 216 && right_pointer == 208" not in base_test or
            "right_value != 204 || right_wide != 216 || right_pointer != 208" not in base_test):
        raise RuntimeError("inherited-member regression lost its same-name/collision shape")
    # A $hash-named TypeInfo row can be created by any of the setTemplateInstantiationInfo
    # stamp sites. The setter has no default primary, so every site must decide one
    # explicitly; this guard enumerates all call sites and rejects a two-argument
    # stamp (a row that would leave publishedOwnerClassTemplatePrimary empty).
    decl = read_text(ROOT / "src/AstNodeTypes_DeclNodes.h")
    if "void setTemplateInstantiationInfo(QualifiedIdentifier base_template, TemplateArgInfoVector args, TemplateDeclId published_primary);" not in decl:
        raise RuntimeError("TypeInfo stamp signature must require an explicit published primary")
    setter_start = decl.index("void setPublishedClassTemplatePrimary(")
    setter = decl[setter_start:decl.index("\n\t}", setter_start)]
    if "journalLegacyTypeInfoInPlaceMutation(*this);" not in setter:
        raise RuntimeError("published primary must be journaled in the legacy type registry")
    ast_source = read_text(ROOT / "src/AstNodeTypes.cpp")
    if (ast_source.count("published_class_primary = row.published_class_primary_;") != 1 or
            ast_source.count("row.published_class_primary_ = snapshot.published_class_primary;") != 1):
        raise RuntimeError("published primary must be captured and restored by legacy rollback")
    stamp_sites = []
    for source in sorted((ROOT / "src").glob("*.cpp")):
        text = re.sub(r"//[^\n]*", "", read_text(source))
        search_from = 0
        while True:
            found = text.find("setTemplateInstantiationInfo(", search_from)
            if found < 0:
                break
            if source.name != "AstNodeTypes.cpp":
                stamp_sites.append((source.name, split_call_arguments(text, found)))
            search_from = found + len("setTemplateInstantiationInfo(")
    if len(stamp_sites) != 20 or any(len(arguments) != 3 for _, arguments in stamp_sites):
        raise RuntimeError("TypeInfo stamp coverage changed: " + repr([(name, len(args)) for name, args in stamp_sites]))
    # Enumerate the dependent-placeholder stamp sites the use-time owner path
    # can reach and require each to publish from a resolved declaration.
    for name, arguments in stamp_sites:
        if name == "Parser_TypeSpecifiers.cpp" and "publishedPrimaryId(placeholder_template_opt)" in "".join(arguments):
            break
    else:
        raise RuntimeError("dependent template placeholder must stamp its resolved primary")
    for name, arguments in stamp_sites:
        if name == "Parser_Templates_Inst_Substitution.cpp" and "publishedPrimaryId(&alias_node)" in "".join(arguments):
            break
    else:
        raise RuntimeError("dependent alias placeholder must stamp its resolved primary")
    expr_stamped = [arguments for name, arguments in stamp_sites
                    if name == "Parser_Expr_PrimaryExpr.cpp" and "findClassTemplatePatternBySpelling(qualified_template_name)" in "".join(arguments)]
    if len(expr_stamped) != 2:
        raise RuntimeError("dependent qualified-owner placeholders must stamp their resolved primary")
    extra_stamp_test = read_text(ROOT / "tests/test_dependent_owner_stamp_coverage_ret0.cpp")
    if ("NON-VACUITY" not in extra_stamp_test or
            "StampHostA<char*>::template Inner<int>::tag" not in extra_stamp_test or
            "StampHostB<char*>::template Inner<int>::tag" not in extra_stamp_test or
            "stamp_first == 14 && stamp_second == 24 && stamp_repeat == 14" not in extra_stamp_test):
        raise RuntimeError("non-2105 stamp regression lost its shape")
    # Partial `$pattern` records: a published canonical pattern environment is
    # the identity and a name lookup is only the documented fallback for
    # unnormalizable constraint identities. The environment record must fail
    # closed when missing and must be consulted before the synthesized spelling.
    partial_source = re.sub(r"//[^\n]*", "", read_text(ROOT / "src/Parser_Templates_Inst_ClassTemplate.cpp"))
    if ("tryGetPartialPatternStructInfo(pattern_environment)" not in partial_source or
            "if (pattern_struct_info == nullptr && pattern_environment) {" not in partial_source or
            "pattern_environment ? getTypesByNameMap().end() : getTypesByNameMap().find(pattern_struct.name())" not in partial_source or
            partial_source.index("tryGetPartialPatternStructInfo(pattern_environment)") >
            partial_source.index("getTypesByNameMap().find(pattern_struct.name())")):
        raise RuntimeError("partial pattern records must be keyed by published environment before spelling fallback")
    # The native harness links only the canonical table and the adapter. A
    # Parser or SemanticAnalysis member-context dependency would be an
    # unresolved link symbol; keep these textual checks so a future probe
    # cannot opt back into either stack.
    for path in (ROOT / "tests/architecture/CanonicalTypeTests.h", SOURCE):
        code = re.sub(r"//[^\n]*", "", read_text(path))
        for forbidden in ("Parser", "SemanticAnalysis", "MemberContext", "member_context_stack"):
            if re.search(r"\b" + forbidden + r"\b", code):
                raise RuntimeError("canonical harness parser dependency: " + path.name + ": " + forbidden)
    for name in ("DeclarationBuilder.h", "DeclarationBuilder.cpp"):
        bridge = read_text(ROOT / "src" / name)
        if re.search(r"\bTypeId\s+(signature_id|return_type_id|internDeclaratorType|internParameterListSignature)\b", bridge):
            raise RuntimeError("telemetry bridge still uses canonical TypeId")


def compile_tu(source, include, obj, cwd):
    """Compile one translation unit to an object against the given headers."""
    if sys.platform == "win32":
        command = [windows_clang_cl(), "/nologo", "/std:c++20", "/EHsc", "/W4", "/WX",
                   "/I" + str(include), "/I" + str(ROOT / "src"),
                   "/c", str(source), "/Fo" + str(obj), "/clang:-fstack-usage"]
    else:
        command = ["clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror",
                   "-I" + str(include), "-I" + str(ROOT / "src"),
                   "-c", str(source), "-fstack-usage", "-o", str(obj)]
    subprocess.run(command, cwd=cwd, check=True)


def link_executable(objects, executable):
    if sys.platform == "win32":
        command = [windows_clang_cl(), "/nologo", *(str(obj) for obj in objects),
                   "/Fe" + str(executable), "/link", "/STACK:1048576"]
    else:
        command = ["clang++", *(str(obj) for obj in objects), "-o", str(executable)]
    subprocess.run(command, cwd=executable.parent, check=True)


def changed_project_files(include):
    """Names of project files whose copy under include differs from src/.

    Files are compared as text so CRLF copies (write_text on Windows) match the
    LF originals, and a file missing from include resolves through the fallback
    -I to the pristine src/ copy, so it is not a change either.
    """
    changed = set()
    for name in PROJECT_FILES:
        candidate = include / name
        if candidate.exists() and read_text(candidate) != read_text(ROOT / "src" / name):
            changed.add(name)
    return changed


def build_pristine():
    """Compile both translation units once against the untouched headers.

    Mutations that leave a TU's inputs byte-identical reuse these objects, so
    the 5s regression TU is not rebuilt for every implementation mutation.
    """
    cache = OUTPUT / "_objcache"
    cache.mkdir(parents=True, exist_ok=True)
    test_obj = cache / ("canonical_types_ret0" + OBJECT_SUFFIX)
    impl_obj = cache / ("CanonicalTypes" + OBJECT_SUFFIX)
    compile_tu(SOURCE, ROOT / "src", test_obj, cache)
    compile_tu(ROOT / "src/CanonicalTypes.cpp", ROOT / "src", impl_obj, cache)
    return {"test": test_obj, "impl": impl_obj}


def build_and_run(name, include, expected, pristine):
    directory = OUTPUT / name
    directory.mkdir(parents=True, exist_ok=True)
    executable = directory / ("test.exe" if sys.platform == "win32" else "test")
    changed = changed_project_files(include)
    if changed & set(TEST_TU_INPUTS):
        test_obj = directory / ("canonical_types_ret0" + OBJECT_SUFFIX)
        compile_tu(SOURCE, include, test_obj, directory)
    else:
        test_obj = pristine["test"]
    if changed & set(IMPL_TU_INPUTS):
        impl_obj = directory / ("CanonicalTypes" + OBJECT_SUFFIX)
        compile_tu(include / "CanonicalTypes.cpp", include, impl_obj, directory)
    else:
        impl_obj = pristine["impl"]
    link_executable((test_obj, impl_obj), executable)
    result = subprocess.run([str(executable)], cwd=ROOT, capture_output=True, text=True)
    # Neither a crash nor a compiler error counts as a rejected mutation.
    if result.returncode != expected:
        raise RuntimeError(f"{name}: exit {result.returncode}, expected {expected}\n"
                           + result.stdout + result.stderr)
    with PRINT_LOCK:
        print(name + ": " + (result.stdout.strip() or result.stderr.strip()))


def run_jobs(jobs, pristine, workers):
    if workers <= 1:
        for name, include, expected in jobs:
            build_and_run(name, include, expected, pristine)
        return
    failures = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
        futures = {pool.submit(build_and_run, name, include, expected, pristine): name
                   for name, include, expected in jobs}
        for future in concurrent.futures.as_completed(futures):
            try:
                future.result()
            except Exception as error:
                failures.append(f"{futures[future]}: {error}")
    if failures:
        raise RuntimeError("mutation builds failed:\n" + "\n".join(sorted(failures)))


def run_gate_mutation(name, before, after):
    directory = OUTPUT / name
    directory.mkdir(parents=True, exist_ok=True)
    for sibling in PROJECT_FILES:
        text = read_text(ROOT / "src" / sibling)
        if sibling == "CanonicalTypes.h":
            if text.count(before) != 1:
                raise RuntimeError("mutation anchor changed: " + name)
            text = text.replace(before, after)
        write_text(directory / sibling, text)
    return (name, directory, 1)


def run_context_mutation(name, before, after):
    """Mutate the context-owned cycle guard; the native regression must reject it."""
    directory = OUTPUT / name
    directory.mkdir(parents=True, exist_ok=True)
    for sibling in PROJECT_FILES:
        text = read_text(ROOT / "src" / sibling)
        if sibling == "FrontendContext.h":
            if text.count(before) != 1:
                raise RuntimeError("mutation anchor changed: " + name)
            text = text.replace(before, after)
        write_text(directory / sibling, text)
    return (name, directory, 1)


def run_template_owner_tag_mutation():
    name = "template_owner_tag"
    before = "const Key key{owner.value, name, kind, signature_index};"
    after = ("const Key key{isTemplateOwnedOwnerId(owner) ?\n"
             "\t\t\t(owner.value & kOwnerIdPayloadMask) | kClassOwnerIdTag : owner.value,\n"
             "\t\t\tname, kind, signature_index};")
    original_template_decls = read_text(ROOT / "src" / "TemplateDeclTable.h")
    if original_template_decls.count(before) != 1:
        raise RuntimeError("mutation anchor changed: " + name)
    directory = OUTPUT / name
    directory.mkdir(parents=True, exist_ok=True)
    for sibling in PROJECT_FILES:
        text = read_text(ROOT / "src" / sibling)
        if sibling == "TemplateDeclTable.h":
            text = text.replace(before, after)
        write_text(directory / sibling, text)
    return (name, directory, 1)


def run_header_mutation(name, filename, before, after):
    """Mutate one project header; the native regression must reject it."""
    directory = OUTPUT / name
    directory.mkdir(parents=True, exist_ok=True)
    for sibling in PROJECT_FILES:
        text = read_text(ROOT / "src" / sibling)
        if sibling == filename:
            if text.count(before) != 1:
                raise RuntimeError("mutation anchor changed: " + name)
            text = text.replace(before, after)
        write_text(directory / sibling, text)
    return (name, directory, 1)


def run_adapter_order_mutation(name, before, after):
    directory = OUTPUT / name
    directory.mkdir(parents=True, exist_ok=True)
    for sibling in PROJECT_FILES:
        text = read_text(ROOT / "src" / sibling)
        if sibling == "CanonicalTypeAdapter.h":
            if text.count(before) != 1:
                raise RuntimeError("mutation anchor changed: " + name)
            text = text.replace(before, after)
        write_text(directory / sibling, text)
    return (name, directory, 1)


# Headers on the boundary-3A classification path that the shared trait evaluator
# and the lazy-constraint evaluator both pull in. They sit on opposite sides of
# the SymbolTable.h -> TemplateRegistry.h include edge, so one of them must not
# include the other. Compiling each alone in its own translation unit is the
# guard: a header that only works after a particular include order fails here.
SELF_CONTAINED_HEADERS = (
    "CanonicalTypeTraits.h",
    "TypeTraitEvaluator.h",
    "TemplateRegistry_Lazy.h",
)


def check_header_self_containment():
    """Compile every classification header as the first include of a fresh TU.

    The unity build hides a broken include cycle because it concatenates
    sources in one fixed order, so the cycle has to be checked in isolation.
    """
    directory = OUTPUT / "_selfcontained"
    directory.mkdir(parents=True, exist_ok=True)
    for header in SELF_CONTAINED_HEADERS:
        source = directory / (header.replace(".", "_") + ".cpp")
        source.write_text('#include "%s"\nint main() { return 0; }\n' % header)
        compile_tu(source, ROOT / "src", source.with_suffix(OBJECT_SUFFIX), directory)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutations", action="store_true")
    parser.add_argument("--template-owner-tag-mutation", action="store_true")
    parser.add_argument("--jobs", type=int, default=0,
                        help="parallel mutation builds (0 = logical CPUs - 1)")
    options = parser.parse_args()
    check_guards()
    check_header_self_containment()
    pristine = build_pristine()
    build_and_run("baseline", ROOT / "src", 0, pristine)
    workers = options.jobs if options.jobs > 0 else max(1, (os.cpu_count() or 2) - 1)
    if options.template_owner_tag_mutation:
        run_jobs([run_template_owner_tag_mutation()], pristine, workers)
        return
    if options.mutations:
        jobs = [
            # The compact deleted-special mask must compare the canonical referent
            # with the owner, keep the reference-kind gate, and enforce the
            # all-remaining-parameters-defaulted rule in the shared helper.
            run_adapter_order_mutation(
                "deleted_special_owner_inverted",
                "table.withoutTopLevelQualifiers(node.child) != owner",
                "table.withoutTopLevelQualifiers(node.child) == owner"),
            run_adapter_order_mutation(
                "deleted_special_reference_kind_dropped",
                "if ((node.kind != CanonicalTypeKind::LValueReference && node.kind != CanonicalTypeKind::RValueReference) ||\n"
                "\t\t!node.child || table.withoutTopLevelQualifiers(node.child) != owner) {",
                "if (!node.child || table.withoutTopLevelQualifiers(node.child) != owner) {"),
            run_adapter_order_mutation(
                "deleted_special_extra_parameter_allowed",
                "!owner || !parameter || minimum_parameter_count != 1",
                "!owner || !parameter || minimum_parameter_count != 2"),
            run_adapter_order_mutation(
                "reversed_declarator_import",
                "for (size_t index = components.size(); index-- > 0;) {",
                "for (size_t index = 0; index < components.size(); ++index) {"),
            run_adapter_order_mutation(
                "skipped_declarator_export",
                "result.components.push_back(\n"
                "\t\t\t\tDeclaratorComponent::pointer(pending_pointer_cv));",
                "if (false) result.components.push_back(\n"
                "\t\t\t\tDeclaratorComponent::pointer(pending_pointer_cv));"),
            # Interleaved member-pointer declarators keep the owner in the
            # canonical node, and structured callable parameters keep their
            # declared order; either change must be rejected by the regression.
            # A dependent owner has no declaration node; it publishes its primary
            # on the TypeInfo row. Dropping that publication makes use-time
            # owner resolution fail closed on every dependent shape and must be
            # rejected by the native regression.
            run_adapter_order_mutation(
                "dependent_owner_ignores_published_primary",
                "inline TemplateDeclId publishedOwnerClassTemplatePrimary(const TypeInfo& info) {\n"
                "\tif (const TemplateDeclId published = info.publishedClassTemplatePrimary()) {\n"
                "\t\treturn published;\n"
                "\t}\n"
                "\treturn publishedClassTemplatePrimary(info);\n"
                "}",
                "inline TemplateDeclId publishedOwnerClassTemplatePrimary(const TypeInfo& info) {\n"
                "\treturn publishedClassTemplatePrimary(info);\n"
                "}"),
            # The helper must fail closed when the base publishes no primary. The
            # mutation ignores that guard and looks the member up under an empty
            # global namespace owner, so the distinct-owner native assertions get
            # no result instead of their published member; they must reject it.
            run_adapter_order_mutation(
                "inherited_member_ignores_published_primary",
                "inline std::optional<TemplateDeclId> publishedInheritedMemberClassTemplate("
                "const TemplateDeclTable& decls, const TypeInfo& base, StringHandle member_name) {\n"
                "\tconst TemplateDeclId base_primary = publishedOwnerClassTemplatePrimary(base);\n"
                "\tif (!base_primary) {\n"
                "\t\treturn std::nullopt;\n"
                "\t}\n"
                "\treturn decls.findPrimaryClassTemplate(ownerIdFromTemplateDecl(base_primary), member_name);\n"
                "}",
                "inline std::optional<TemplateDeclId> publishedInheritedMemberClassTemplate("
                "const TemplateDeclTable& decls, const TypeInfo& base, StringHandle member_name) {\n"
                "\t(void)base;\n"
                "\treturn decls.findPrimaryClassTemplate(ownerIdFromNamespaceHandle(NamespaceHandle{}), member_name);\n"
                "}"),
            run_adapter_order_mutation(
                "lost_interleaved_member_owner",
                "const TypeId owner = component.memberOwnerType()\n"
                "\t\t\t\t? component.memberOwnerType()\n"
                "\t\t\t\t: table.record(component.memberOwnerEntity());\n"
                "\t\t\tid = table.qualify(\n"
                "\t\t\t\ttable.memberFunctionPointer(owner, imported_function.type),",
                "const TypeId owner = table.record(EntityId{1});\n"
                "\t\t\tid = table.qualify(\n"
                "\t\t\t\ttable.memberFunctionPointer(owner, imported_function.type),"),
            run_adapter_order_mutation(
                "reversed_ordered_function_parameters",
                "parameters.reserve(structured_parameters.size());\n"
                "\t\tfor (const FunctionType& parameter : structured_parameters) {",
                "parameters.reserve(structured_parameters.size());\n"
                "\t\tfor (size_t index = structured_parameters.size(); index-- > 0;) {\n"
                "\t\t\tconst FunctionType& parameter = structured_parameters[index];"),
            # The selection gate must reject a request whose canonical id
            # differs from the declaration's; an unconditional accept drops
            # that contract and the unit regression has to fail.
            run_gate_mutation(
                "selection_gate_accepts_everything",
                "return request_key == declaration_key;",
                "return true;"),
            # The wrapper gates and their owner-shape comparison must also be
            # behaviorally exercised by the native regression. An unconditional
            # accept or a dropped owner-shape check must be rejected.
            run_gate_mutation(
                "selection_owner_shape_accepts_everything",
                "return canonicalSpecializationSelectionAllowed(request_key, declaration_key);",
                "return true;"),
            run_gate_mutation(
                "selection_owner_shape_ignores_owner",
                "if (request_has_owner != declaration_has_owner) {\n\t\treturn true;\n\t}",
                "if (false && request_has_owner != declaration_has_owner) {\n\t\treturn true;\n\t}"),
            # The AST-dependent parser wrappers cannot be linked into this
            # harness, but every decision they make is delegated to one of these
            # native helpers. Reject an unconditional rejection of a side that
            # cannot publish: the documented contract keeps the flat registry
            # authoritative there rather than fabricating identity.
            run_gate_mutation(
                "selection_gate_rejects_unpublishable_side",
                "inline bool canonicalSpecializationSelectionAllowed(TypeId request_key, TypeId declaration_key) {\n"
                "\tif (!request_key || !declaration_key) {\n\t\treturn true;\n\t}",
                "inline bool canonicalSpecializationSelectionAllowed(TypeId request_key, TypeId declaration_key) {\n"
                "\tif (!request_key || !declaration_key) {\n\t\treturn false;\n\t}"),
            run_gate_mutation(
                "selection_owner_shape_rejects_unpublishable_side",
                "inline bool canonicalSpecializationOwnerShapeAllows(CanonicalTypeTable& table, TypeId request_key, TypeId declaration_key) {\n"
                "\tif (!request_key || !declaration_key) {\n\t\treturn true;\n\t}",
                "inline bool canonicalSpecializationOwnerShapeAllows(CanonicalTypeTable& table, TypeId request_key, TypeId declaration_key) {\n"
                "\tif (!request_key || !declaration_key) {\n\t\treturn false;\n\t}"),
            # The context-owned cycle set is the authority for keyable
            # requests. Accepting a second begin for the same canonical TypeId
            # must break the native re-entry regression, not just the textual
            # architecture guard.
            run_context_mutation(
                "context_cycle_guard_accepts_reentry",
                "\t\tconst bool inserted = in_flight_.insert(key.value).second;",
                "\t\tin_flight_.insert(key.value);\n\t\tconst bool inserted = true;"),
            # The unkeyable path uses the same context-owned cycle state with a
            # flat key. Accepting re-entry, or dropping its journal restore,
            # must fail the native flat-cycle regression rather than only the
            # static architecture guard.
            run_context_mutation(
                "flat_cycle_guard_accepts_reentry",
                "\t\tconst bool inserted = flat_in_flight_.insert(key).second;",
                "\t\tflat_in_flight_.insert(key);\n\t\tconst bool inserted = true;"),
            run_context_mutation(
                "flat_cycle_rollback_dropped",
                "\t\tconst size_t journal_mark_flat = mark.flat_journal_size;",
                "\t\tconst size_t journal_mark_flat = flat_journal_.size();"),
            # A rolled-back speculative publication must not survive as the
            # sole record of a keyable specialization. Dropping either erasure
            # leaves a stale declaration or instantiation and the publication
            # regression has to fail.
            run_context_mutation(
                "context_declaration_rollback_dropped",
                "\t\t\t\tdeclarations_.erase(entry.key);",
                "\t\t\t\t(void)entry.key;"),
            run_context_mutation(
                "context_instantiation_rollback_dropped",
                "\t\t\t\tinstantiations_.erase(entry.key);",
                "\t\t\t\t(void)entry.key;"),
        ]
        original = read_text(IMPL)
        mutations = {
            # Item 5: declaration, converted value and owner are all part of
            # specialization identity; dropping any of them must fail.
            "lost_specialization_primary": (
                ".child = rebuildMixedTemplateArgListUnlocked(arguments),\n"
                "\t\t\t.kind = CanonicalTypeKind::TemplateSpecialization,\n"
                "\t\t\t.builtin = CanonicalBuiltinKind::Void,\n"
                "\t\t\t.qualifiers = CVQualifier::None,\n"
                "\t\t\t.flags = CanonicalTypeNodeFlags::None,\n"
                "\t\t\t.array_extent = packTemplateSpecializationExtent(primary, TypeId{}),",
                ".child = rebuildMixedTemplateArgListUnlocked(arguments),\n"
                "\t\t\t.kind = CanonicalTypeKind::TemplateSpecialization,\n"
                "\t\t\t.builtin = CanonicalBuiltinKind::Void,\n"
                "\t\t\t.qualifiers = CVQualifier::None,\n"
                "\t\t\t.flags = CanonicalTypeNodeFlags::None,\n"
                "\t\t\t.array_extent = packTemplateSpecializationExtent(TemplateDeclId{}, TypeId{}),"),
            "lost_specialization_owner": (
                ".array_extent = packTemplateSpecializationExtent(member_primary, owner_specialization),",
                ".array_extent = packTemplateSpecializationExtent(member_primary, TypeId{}),"),
            "lost_integral_value_type": (
                "return internUnlocked({.child = value_type, .kind = CanonicalTypeKind::IntegralValue, .builtin = CanonicalBuiltinKind::Void,",
                "return internUnlocked({.child = TypeId{}, .kind = CanonicalTypeKind::IntegralValue, .builtin = CanonicalBuiltinKind::Void,"),
            "lost_nested_record_owner": (
                "return internUnlocked({.child = owner, .kind = CanonicalTypeKind::NestedRecord,",
                "return internUnlocked({.child = TypeId{}, .kind = CanonicalTypeKind::NestedRecord,"),
            "lost_nested_record_entity": (
                ".flags = CanonicalTypeNodeFlags::None, .array_extent = entity.value});",
                ".flags = CanonicalTypeNodeFlags::None, .array_extent = 1});"),
            "lost_function_pointer_target_entity": (
                ".flags = CanonicalTypeNodeFlags::None, .array_extent = target.value});",
                ".flags = CanonicalTypeNodeFlags::None, .array_extent = 1});"),
            "lost_function_pointer_declared_type": (
                ".child = pointer_type, .kind = CanonicalTypeKind::FunctionPointerValue",
                ".child = TypeId{}, .kind = CanonicalTypeKind::FunctionPointerValue"),
            "lost_function_pointer_signature_check": (
                "if (!isCanonicalFunctionPointerTargetCompatible(source, destination)) {",
                "if (false && !isCanonicalFunctionPointerTargetCompatible(source, destination)) {"),
            "lost_function_pointer_entity_check": (
                "if (!target || pointer.kind != CanonicalTypeKind::Pointer ||",
                "if (false || pointer.kind != CanonicalTypeKind::Pointer ||"),
            "lost_dependent_qualifier": (
                ".child = qualifier,\n\t\t\t.kind = CanonicalTypeKind::DependentName,",
                ".child = TypeId{1},\n\t\t\t.kind = CanonicalTypeKind::DependentName,"),
            "lost_specialization_dependent_qualifier": (
                "kind == CanonicalTypeKind::TemplateParameter ||\n"
                "\t\t\tkind == CanonicalTypeKind::TemplateSpecialization ||\n"
                "\t\t\tkind == CanonicalTypeKind::AliasTemplateSpecialization ||\n"
                "\t\t\tkind == CanonicalTypeKind::DependentName ||",
                "kind == CanonicalTypeKind::TemplateParameter ||\n"
                "\t\t\tkind == CanonicalTypeKind::DependentName ||"),
            "lost_dependent_identifier": (
                "return name_link;",
                "return TypeId{1};"),
            "lost_dependent_template_member_args": (
                "packDependentTemplateMemberExtent(\n"
                "\t\t\t\tpackIdentifierBytesUnlocked(identifier), arg_link),",
                "packDependentTemplateMemberExtent(\n"
                "\t\t\t\tpackIdentifierBytesUnlocked(identifier), TypeId{}),"),
            "lost_dependent_name_tail": (
                ".child = name_link,\n\t\t\t\t.kind = CanonicalTypeKind::NameBytes,",
                ".child = TypeId{},\n\t\t\t\t.kind = CanonicalTypeKind::NameBytes,"),
            "name_bytes_as_type": (
                "kind == CanonicalTypeKind::NameBytes;",
                "false;"),
            "duplicate_identity": ("if (existing != ids_.end()) {", "if (false) {"),
            # Parse-order and string-table-order evidence: composite TypeIds
            # must be deduplicated by structure, identifier links must carry
            # byte content rather than table insertion state, and dependent
            # template-member arguments must keep declared order.
            "composite_interning_by_request_order": (
                "const auto existing = ids_.find(node);\n"
                "\t\tif (existing != ids_.end()) {\n"
                "\t\t\treturn existing->second;\n"
                "\t\t}",
                "const auto existing = node.kind == CanonicalTypeKind::Builtin ? ids_.find(node) : ids_.end();\n"
                "\t\tif (existing != ids_.end()) {\n"
                "\t\t\treturn existing->second;\n"
                "\t\t}"),
            "identifier_bytes_from_table_order": (
                ".array_extent = bytes,", ".array_extent = bytes ^ static_cast<uint64_t>(live_count_),"),
            "lost_member_object_pointee": (
                ".child = pointee,\n"
                "\t\t\t.kind = CanonicalTypeKind::MemberObjectPointer,",
                ".child = TypeId{1},\n"
                "\t\t\t.kind = CanonicalTypeKind::MemberObjectPointer,"),
            "lost_member_function_owner": (
                ".child = function,\n"
                "\t\t\t.kind = CanonicalTypeKind::MemberFunctionPointer,\n"
                "\t\t\t.builtin = CanonicalBuiltinKind::Void,\n"
                "\t\t\t.qualifiers = CVQualifier::None,\n"
                "\t\t\t.flags = CanonicalTypeNodeFlags::None,\n"
                "\t\t\t.array_extent = record_owner.value,",
                ".child = function,\n"
                "\t\t\t.kind = CanonicalTypeKind::MemberFunctionPointer,\n"
                "\t\t\t.builtin = CanonicalBuiltinKind::Void,\n"
                "\t\t\t.qualifiers = CVQualifier::None,\n"
                "\t\t\t.flags = CanonicalTypeNodeFlags::None,\n"
                "\t\t\t.array_extent = record_owner.value & 0u,"),
            "reversed_dependent_template_member_arguments": (
                "for (size_t index = arguments.size(); index-- > 0;) {\n"
                "\t\t\tconst TypeId argument = arguments[index];\n"
                "\t\t\tconst CanonicalTypeNode argument_node = nodeUnlocked(argument);\n"
                "\t\t\tif (isInternalLink(argument_node.kind)) {\n"
                "\t\t\t\tthrow InternalError(\"canonical type: invalid dependent template-member argument\");",
                "for (size_t index = 0; index < arguments.size(); ++index) {\n"
                "\t\t\tconst TypeId argument = arguments[index];\n"
                "\t\t\tconst CanonicalTypeNode argument_node = nodeUnlocked(argument);\n"
                "\t\t\tif (isInternalLink(argument_node.kind)) {\n"
                "\t\t\t\tthrow InternalError(\"canonical type: invalid dependent template-member argument\");"),
            "lost_pointee": (
                ".child = pointee,\n"
                "\t\t\t.kind = CanonicalTypeKind::Pointer,",
                ".child = TypeId{1},\n"
                "\t\t\t.kind = CanonicalTypeKind::Pointer,"),
            "lost_cv_union": ("qualifiers |= input.qualifiers;", "qualifiers = input.qualifiers;"),
            "lost_reference_collapse": (
                "// [dcl.ref] reference collapsing: only && combined with && stays &&.\n"
                "\t\t\tif (input.kind == CanonicalTypeKind::LValueReference) {\n"
                "\t\t\t\tkind = CanonicalTypeKind::LValueReference;",
                "// [dcl.ref] reference collapsing: only && combined with && stays &&.\n"
                "\t\t\tif (input.kind == CanonicalTypeKind::LValueReference) {\n"
                "\t\t\t\tkind = CanonicalTypeKind::RValueReference;"),
            "lost_rollback": ("if (!commit) {", "if (!commit && false) {"),
            "lost_value_provenance": ("range->generation != binding.generation_", "false"),
            "cv_on_reference": ("qualifiers == CVQualifier::None || isReference(input.kind)",
                                "qualifiers == CVQualifier::None"),
            "lost_array_extent": (".array_extent = extent,", ".array_extent = 1 + extent * 0,"),
            "lost_array_element": (".child = element,", ".child = TypeId{1},"),
            "lost_unknown_bound": ("return arrayUnlocked(element, 0, CanonicalTypeNodeFlags::None);",
                                   "return arrayUnlocked(element, 1, CanonicalTypeNodeFlags::KnownArrayBound);"),
            "lost_array_cv": ("while (input.kind == CanonicalTypeKind::Array) {",
                              "while (false && input.kind == CanonicalTypeKind::Array) {"),
            "lost_function_param": (
                ".array_extent = packFunctionArrayExtent(param_link, dependent_noexcept),",
                ".array_extent = packFunctionArrayExtent(TypeId{}, dependent_noexcept),"),
            "lost_dependent_noexcept": (
                "if (dependent_noexcept) {\n"
                "\t\t\tflags |= CanonicalTypeNodeFlags::DependentNoexceptFunction;\n"
                "\t\t}",
                "if (false && dependent_noexcept) {\n"
                "\t\t\tflags |= CanonicalTypeNodeFlags::DependentNoexceptFunction;\n"
                "\t\t}"),
            "lost_function_cv_merge": (
                "// [dcl.fct]: cv-qualifiers on a function type are part of that type.\n"
                "\t\tif (input.kind == CanonicalTypeKind::Function) {\n"
                "\t\t\tinput.qualifiers |= qualifiers;\n"
                "\t\t\treturn internUnlocked(input);\n"
                "\t\t}",
                "// [dcl.fct]: cv-qualifiers on a function type are part of that type.\n"
                "\t\tif (input.kind == CanonicalTypeKind::Function) {\n"
                "\t\t\treturn type;\n"
                "\t\t}"),
            "lost_variadic": (
                "if (is_variadic) {\n\t\t\tflags |= CanonicalTypeNodeFlags::VariadicFunction;\n\t\t}",
                "if (false && is_variadic) {\n\t\t\tflags |= CanonicalTypeNodeFlags::VariadicFunction;\n\t\t}"),
            "lost_noexcept": (
                "if (is_noexcept) {\n\t\t\tflags |= CanonicalTypeNodeFlags::NoexceptFunction;\n\t\t}",
                "if (false && is_noexcept) {\n\t\t\tflags |= CanonicalTypeNodeFlags::NoexceptFunction;\n\t\t}"),
            "lost_calling_convention": (
                ".builtin = static_cast<CanonicalBuiltinKind>(calling_convention),",
                ".builtin = static_cast<CanonicalBuiltinKind>(CanonicalCallingConvention::Default),"),
            "lost_dll_linkage": (
                "if (dll_linkage == CanonicalDllLinkage::Import) {\n"
                "\t\t\tflags |= CanonicalTypeNodeFlags::FunctionDllImport;\n"
                "\t\t} else if (dll_linkage == CanonicalDllLinkage::Export) {\n"
                "\t\t\tflags |= CanonicalTypeNodeFlags::FunctionDllExport;\n"
                "\t\t}",
                "if (false && dll_linkage == CanonicalDllLinkage::Import) {\n"
                "\t\t\tflags |= CanonicalTypeNodeFlags::FunctionDllImport;\n"
                "\t\t} else if (false && dll_linkage == CanonicalDllLinkage::Export) {\n"
                "\t\t\tflags |= CanonicalTypeNodeFlags::FunctionDllExport;\n"
                "\t\t}"),
            "lost_specialization_member_owner_substitution": (
                "const TypeId substituted_owner = classOwnerUnlocked(memo.at(original_owner.value));",
                "const TypeId substituted_owner = classOwnerUnlocked(original_owner);"),
            "lost_member_owner": (
                "TypeId CanonicalTypeTable::memberObjectPointer(TypeId owner, TypeId pointee) {\n"
                "\t\tstd::lock_guard lock(mutex_);\n"
                "\t\tcheckTransactionThread();\n"
                "\t\tconst TypeId record_owner = classOwnerUnlocked(owner);",
                "TypeId CanonicalTypeTable::memberObjectPointer(TypeId owner, TypeId pointee) {\n"
                "\t\tstd::lock_guard lock(mutex_);\n"
                "\t\tcheckTransactionThread();\n"
                "\t\tclassOwnerUnlocked(owner);\n"
                "\t\tconst TypeId record_owner = TypeId{1};"),
            "lost_record_entity": (
                ".kind = CanonicalTypeKind::Record,\n"
                "\t\t\t.builtin = CanonicalBuiltinKind::Void,\n"
                "\t\t\t.qualifiers = CVQualifier::None,\n"
                "\t\t\t.flags = CanonicalTypeNodeFlags::None,\n"
                "\t\t\t.array_extent = entity.value,",
                ".kind = CanonicalTypeKind::Record,\n"
                "\t\t\t.builtin = CanonicalBuiltinKind::Void,\n"
                "\t\t\t.qualifiers = CVQualifier::None,\n"
                "\t\t\t.flags = CanonicalTypeNodeFlags::None,\n"
                "\t\t\t.array_extent = 1,"),
            "lost_enum_entity": (
                ".kind = CanonicalTypeKind::Enum,\n"
                "\t\t\t.builtin = CanonicalBuiltinKind::Void,\n"
                "\t\t\t.qualifiers = CVQualifier::None,\n"
                "\t\t\t.flags = CanonicalTypeNodeFlags::None,\n"
                "\t\t\t.array_extent = entity.value,",
                ".kind = CanonicalTypeKind::Enum,\n"
                "\t\t\t.builtin = CanonicalBuiltinKind::Void,\n"
                "\t\t\t.qualifiers = CVQualifier::None,\n"
                "\t\t\t.flags = CanonicalTypeNodeFlags::None,\n"
                "\t\t\t.array_extent = 1,"),
            "lost_template_parameter": (
                ".array_extent = packTemplateParameterExtent(template_decl, parameter_index),",
                ".array_extent = packTemplateParameterExtent(TemplateDeclId{1}, parameter_index),"),
            "lost_substitute_parameter": (
                "memo.emplace(frame.id.value, args[index].type);",
                "memo.emplace(frame.id.value, frame.id);"),
            "lost_explicit_alias_resolution": (
                "return resolveNestedAliasGraphUnlocked(type, AliasExpansion::Concrete);",
                "return type;"),
            "lost_alias_parameter_kind_check": (
                "\t\t\t\t\tfor (size_t index = 0; index < arguments.size(); ++index) {\n"
                "\t\t\t\t\t\tif (arguments[index].kind != target->second.parameter_kinds[index] &&\n"
                "\t\t\t\t\t\t\t!(arguments[index].kind == CanonicalTemplateArgKind::Value && "
                "target->second.parameter_kinds[index] == CanonicalTemplateArgKind::NonType)) {\n"
                "\t\t\t\t\t\t\texpand = false;\n"
                "\t\t\t\t\t\t\tbreak;\n"
                "\t\t\t\t\t\t}",
                "\t\t\t\t\tfor (size_t index = 0; index < arguments.size(); ++index) {\n"
                "\t\t\t\t\t\tif (false) {\n"
                "\t\t\t\t\t\t\texpand = false;\n"
                "\t\t\t\t\t\t\tbreak;\n"
                "\t\t\t\t\t\t}"),
            "lost_nested_pointer_redirect": (
                "\t\t\tcase CanonicalTypeKind::Pointer: {\n"
                "\t\t\t\tconst TypeId child = memo.at(memoKey(frame.scope, node.child));",
                "\t\t\tcase CanonicalTypeKind::Pointer: {\n"
                "\t\t\t\tconst TypeId child = node.child;"),
            "lost_member_alias_owner_dependent_argument": (
                "if (isDependentAliasArgumentUnlocked(value) ||\n"
                "\t\t\t\tisInternalLink(nodeUnlocked(value).kind)) {\n"
                "\t\t\t\treturn std::nullopt;\n"
                "\t\t\t}",
                "if (false) {\n"
                "\t\t\t\treturn std::nullopt;\n"
                "\t\t\t}"),
            "lost_member_alias_owner_arity": (
                "if (!templateParameterReferencesCoveredUnlocked(published->second.target,\n"
                "\t\t\t\tpublished->second.owner, owner_arguments.size()) ||",
                "if (false ||"),
            "lost_member_alias_use_identity": (
                "packDependentMemberAliasExtent(member, arg_link),",
                "packDependentMemberAliasExtent(TemplateDeclId{member.value + 1u}, arg_link),"),
            "lost_alias_template_placeholder_replacement": (
                "if (placeholder_decl == env && placeholder_index < args.size() &&\n"
                "\t\t\t\t\t\t\targs[placeholder_index].kind == CanonicalTemplateArgKind::Template) {\n"
                "\t\t\t\t\t\t\trebuilt_mixed.push_back(CanonicalTemplateArgument::makeTemplate(\n"
                "\t\t\t\t\t\t\t\targs[placeholder_index].template_decl, args[placeholder_index].type));\n"
                "\t\t\t\t\t\t\tunchanged = false;",
                "if (false) {\n"
                "\t\t\t\t\t\t\trebuilt_mixed.push_back(CanonicalTemplateArgument::makeTemplate(\n"
                "\t\t\t\t\t\t\t\targs[placeholder_index].template_decl, args[placeholder_index].type));\n"
                "\t\t\t\t\t\t\tunchanged = false;"),
            "lost_substitute_function_return": (
                "const TypeId substituted_return = memo.at(node.child.value);",
                "const TypeId substituted_return = node.child;"),
            "lost_substitute_function_parameter": (
                "const CanonicalTypeNode parameter_link_node = nodeUnlocked(param_link);\n"
                "\t\t\t\t\tconst TypeId original =\n"
                "\t\t\t\t\t\tTypeId{static_cast<uint32_t>(parameter_link_node.array_extent)};\n"
                "\t\t\t\t\tconst TypeId substituted = memo.at(original.value);",
                "const CanonicalTypeNode parameter_link_node = nodeUnlocked(param_link);\n"
                "\t\t\t\t\tconst TypeId original =\n"
                "\t\t\t\t\t\tTypeId{static_cast<uint32_t>(parameter_link_node.array_extent)};\n"
                "\t\t\t\t\tconst TypeId substituted = original;"),
            "lost_substitute_member_pointer_pointee": (
                "const TypeId substituted_pointee = memo.at(node.child.value);",
                "const TypeId substituted_pointee = node.child;"),
            "lost_substitute_function_dependent_noexcept": (
                ".array_extent = packFunctionArrayExtent(\n"
                "\t\t\t\t\t\trebuilt_param_link, unpackFunctionDependentNoexcept(node.array_extent)),",
                ".array_extent = packFunctionArrayExtent(\n"
                "\t\t\t\t\t\trebuilt_param_link, ExprId{}),"),
            "lost_substitute_function_cv": (
                ".kind = CanonicalTypeKind::Function,\n"
                "\t\t\t\t\t.builtin = node.builtin,\n"
                "\t\t\t\t\t.qualifiers = node.qualifiers,\n"
                "\t\t\t\t\t.flags = node.flags,",
                ".kind = CanonicalTypeKind::Function,\n"
                "\t\t\t\t\t.builtin = node.builtin,\n"
                "\t\t\t\t\t.qualifiers = CVQualifier::None,\n"
                "\t\t\t\t\t.flags = node.flags,"),
            "lost_template_specialization": (
                ".child = rebuildMixedTemplateArgListUnlocked(arguments),\n"
                "\t\t\t.kind = CanonicalTypeKind::TemplateSpecialization,\n"
                "\t\t\t.builtin = CanonicalBuiltinKind::Void,\n"
                "\t\t\t.qualifiers = CVQualifier::None,\n"
                "\t\t\t.flags = CanonicalTypeNodeFlags::None,\n"
                "\t\t\t.array_extent = packTemplateSpecializationExtent(primary, TypeId{}),",
                ".child = rebuildMixedTemplateArgListUnlocked(arguments),\n"
                "\t\t\t.kind = CanonicalTypeKind::TemplateSpecialization,\n"
                "\t\t\t.builtin = CanonicalBuiltinKind::Void,\n"
                "\t\t\t.qualifiers = CVQualifier::None,\n"
                "\t\t\t.flags = CanonicalTypeNodeFlags::None,\n"
                "\t\t\t.array_extent = 1,"),
            "lost_member_template_owner": (
                ".array_extent = packTemplateSpecializationExtent(member_primary, owner_specialization),",
                ".array_extent = packTemplateSpecializationExtent(member_primary, TypeId{}),"),
            "lost_specialization_argument_order": (
                "TypeId CanonicalTypeTable::rebuildMixedTemplateArgListUnlocked(std::span<const CanonicalTemplateArgument> arguments) {\n"
                "\t\tTypeId arg_link{};\n"
                "\t\tfor (size_t index = arguments.size(); index-- > 0;) {",
                "TypeId CanonicalTypeTable::rebuildMixedTemplateArgListUnlocked(std::span<const CanonicalTemplateArgument> arguments) {\n"
                "\t\tTypeId arg_link{};\n"
                "\t\tfor (size_t index = 0; index < arguments.size(); ++index) {"),
            "lost_nttp_spec_arg": (
                ".kind = CanonicalTypeKind::NonTypeTemplateArg,\n"
                "\t\t\t\t\t.builtin = CanonicalBuiltinKind::Void,\n"
                "\t\t\t\t\t.qualifiers = CVQualifier::None,\n"
                "\t\t\t\t\t.flags = CanonicalTypeNodeFlags::None,\n"
                "\t\t\t\t\t.array_extent = argument.expr.value,",
                ".kind = CanonicalTypeKind::NonTypeTemplateArg,\n"
                "\t\t\t\t\t.builtin = CanonicalBuiltinKind::Void,\n"
                "\t\t\t\t\t.qualifiers = CVQualifier::None,\n"
                "\t\t\t\t\t.flags = CanonicalTypeNodeFlags::None,\n"
                "\t\t\t\t\t.array_extent = 1,"),
            "lost_template_template_spec_arg": (
                ".kind = CanonicalTypeKind::TemplateTemplateArg,\n"
                "\t\t\t\t\t.builtin = CanonicalBuiltinKind::Void,\n"
                "\t\t\t\t\t.qualifiers = CVQualifier::None,\n"
                "\t\t\t\t\t.flags = CanonicalTypeNodeFlags::None,\n"
                "\t\t\t\t\t.array_extent = static_cast<uint64_t>(argument.template_decl.value) |\n"
                "\t\t\t\t\t\t(static_cast<uint64_t>(argument.type.value) << 32),",
                ".kind = CanonicalTypeKind::TemplateTemplateArg,\n"
                "\t\t\t\t\t.builtin = CanonicalBuiltinKind::Void,\n"
                "\t\t\t\t\t.qualifiers = CVQualifier::None,\n"
                "\t\t\t\t\t.flags = CanonicalTypeNodeFlags::None,\n"
                "\t\t\t\t\t.array_extent = static_cast<uint64_t>(1) |\n"
                "\t\t\t\t\t\t(static_cast<uint64_t>(argument.type.value) << 32),"),
            "lost_template_template_owner_payload": (
                ".kind = CanonicalTypeKind::TemplateTemplateArg,\n"
                "\t\t\t\t\t.builtin = CanonicalBuiltinKind::Void,\n"
                "\t\t\t\t\t.qualifiers = CVQualifier::None,\n"
                "\t\t\t\t\t.flags = CanonicalTypeNodeFlags::None,\n"
                "\t\t\t\t\t.array_extent = static_cast<uint64_t>(argument.template_decl.value) |\n"
                "\t\t\t\t\t\t(static_cast<uint64_t>(argument.type.value) << 32),",
                ".kind = CanonicalTypeKind::TemplateTemplateArg,\n"
                "\t\t\t\t\t.builtin = CanonicalBuiltinKind::Void,\n"
                "\t\t\t\t\t.qualifiers = CVQualifier::None,\n"
                "\t\t\t\t\t.flags = CanonicalTypeNodeFlags::None,\n"
                "\t\t\t\t\t.array_extent = static_cast<uint64_t>(argument.template_decl.value),"),
            "lost_dependent_template_template_spec_arg": (
                ".kind = CanonicalTypeKind::DependentTemplateTemplateArg,\n"
                "\t\t\t\t\t.builtin = CanonicalBuiltinKind::Void,\n"
                "\t\t\t\t\t.qualifiers = CVQualifier::None,\n"
                "\t\t\t\t\t.flags = CanonicalTypeNodeFlags::None,\n"
                "\t\t\t\t\t.array_extent = packTemplateParameterExtent(\n"
                "\t\t\t\t\t\targument.template_decl,\n"
                "\t\t\t\t\t\targument.template_parameter_index),",
                ".kind = CanonicalTypeKind::DependentTemplateTemplateArg,\n"
                "\t\t\t\t\t.builtin = CanonicalBuiltinKind::Void,\n"
                "\t\t\t\t\t.qualifiers = CVQualifier::None,\n"
                "\t\t\t\t\t.flags = CanonicalTypeNodeFlags::None,\n"
                "\t\t\t\t\t.array_extent = 0,"),
            "lost_union_variant_selector": (
                "static_cast<uint64_t>(selector) << 48",
                "static_cast<uint64_t>(selector & 0u) << 48"),
            "lost_union_group_identity": (
                "static_cast<uint64_t>(first_variant) << 32",
                "static_cast<uint64_t>(first_variant & 0u) << 32"),
            "lost_union_payload_identity": (
                "static_cast<uint64_t>(link.value) |",
                "static_cast<uint64_t>(link.value & 0u) |"),
            "lost_union_variant_type_check": (
                "if (payload.child != expected) throw InternalError",
                "if (false && payload.child != expected) throw InternalError"),
            "lost_union_group_end_check": (
                "if (in_union) throw InternalError",
                "if (false && in_union) throw InternalError"),
            "lost_structural_value_class": (
                ".child = class_type, .kind = CanonicalTypeKind::StructuralValue",
                ".child = TypeId{}, .kind = CanonicalTypeKind::StructuralValue"),
            "lost_structural_value_members": (
                "packStructuralValueExtent(members, base_count)",
                "packStructuralValueExtent(TypeId{members.value & 0u}, base_count)"),
            "lost_structural_base_boundary": (
                "packStructuralValueExtent(members, base_count)",
                "packStructuralValueExtent(members, base_count & 0u)"),
            "lost_structural_array_elements": (
                "packStructuralArrayExtent(elements, static_cast<uint32_t>(element_values.size()))",
                "packStructuralArrayExtent(TypeId{elements.value & 0u}, static_cast<uint32_t>(element_values.size()))"),
            "lost_structural_array_count": (
                "packStructuralArrayExtent(elements, static_cast<uint32_t>(element_values.size()))",
                "packStructuralArrayExtent(elements, 0)"),
            "lost_record_layout": (
                "return entity && record_layout_ids_.contains(entity.value);",
                "return entity && false;"),
            "lost_enum_layout": (
                "return entity && enum_layout_ids_.contains(entity.value);",
                "return entity && false;"),
            "lost_record_field_schema": (
                "return owner && record_field_schema_ids_.contains(owner.value);",
                "return owner && false;"),
            "lost_specialization_field_member_type": (
                "if (members[index].type != class_type_schema_types_[schema.member_begin + index]) {",
                "if (false && members[index].type != class_type_schema_types_[schema.member_begin + index]) {"),
            "lost_specialization_field_member_count": (
                "!bases.empty() || members.size() != schema.member_count || !class_base_schema_ids_.contains(owner.value)",
                "!bases.empty() || !class_base_schema_ids_.contains(owner.value)"),
            "lost_specialization_field_base_publication": (
                "!bases.empty() || members.size() != schema.member_count || !class_base_schema_ids_.contains(owner.value)",
                "!bases.empty() || members.size() != schema.member_count"),
            "lost_member_function_value_signature": (
                "if (!signature || signature != type.child)", "if (!signature)"),
            "lost_member_function_value_ordinal": (
                "if (function_ordinal >= schema.member_count)", "if (false && function_ordinal >= schema.member_count)"),
            "lost_member_function_signature_rollback": (
                "class_type_schema_ids_.erase(classTypeSchemaKey(header.type, header.kind));",
                "class_type_schema_ids_.erase(classTypeSchemaKey(header.type, CanonicalClassTypeSchemaKind::Subobjects));"),
            "lost_member_function_signature_dependent_check": (
                "nodeUnlocked(entry).kind != CanonicalTypeKind::Function || hasDependentTypeComponentsUnlocked(entry, true)",
                "nodeUnlocked(entry).kind != CanonicalTypeKind::Function"),
            "lost_class_type_schema_republication": (
                "if (class_type_schema_types_[header.member_begin + index] != entries[index]) {",
                "if (false && class_type_schema_types_[header.member_begin + index] != entries[index]) {"),
            "lost_named_type_member_schema": (
                "return entity && named_type_member_schema_ids_.contains(entity.value);",
                "return entity && false;"),
            "lost_dependent_tip_resolve": (
                "if (nodeUnlocked(type).kind != CanonicalTypeKind::DependentName) {\n"
                "\t\t\treturn type;\n"
                "\t\t}",
                "if (nodeUnlocked(type).kind != CanonicalTypeKind::DependentName) {\n"
                "\t\t\treturn type;\n"
                "\t\t}\n"
                "\t\treturn type;"),
        }
        for name, (before, after) in mutations.items():
            before = deindent(before)
            after = deindent(after)
            if original.count(before) != 1:
                raise RuntimeError("mutation anchor changed: " + name)
            directory = OUTPUT / name
            directory.mkdir(parents=True, exist_ok=True)
            for sibling in PROJECT_FILES:
                write_text(directory / sibling, read_text(ROOT / "src" / sibling))
            write_text(directory / IMPL.name, original.replace(before, after))
            jobs.append((name, directory, 1))
        for name, header, before, after in (
            ("lost_nested_record_class_kind", "CanonicalTypes.h",
             "return kind == CanonicalTypeKind::Record || kind == CanonicalTypeKind::TemplateSpecialization || "
             "kind == CanonicalTypeKind::NestedRecord;",
             "return kind == CanonicalTypeKind::Record || kind == CanonicalTypeKind::TemplateSpecialization;"),
            ("lost_member_function_signature_kind", "CanonicalTypes.h",
             "return static_cast<uint64_t>(type.value) | (static_cast<uint64_t>(kind) << 32);",
             "return static_cast<uint64_t>(type.value) | (static_cast<uint64_t>(kind) & 0u);"),
            ("structural_enum_identity", "CanonicalTypeAdapter.h",
             "return table.integralValue(field_type, converted_bits);",
             "return table.integralValue(table.enumLayout(table.enumEntity(field_type)).underlying_type, converted_bits);"),
            ("structural_enum_width", "CanonicalTypeAdapter.h",
             "storage_size = layout.size_bytes;",
             "storage_size = layout.size_bytes & 0u;"),
            ("structural_enum_normalization", "CanonicalTypeAdapter.h",
             "normalizeIntegralImmediateValue(bits, *category, converted_width)",
             "normalizeIntegralImmediateValue(bits, *category, converted_width) & 0xffu"),
            ("adapter_integral_spec_arg", "CanonicalTypeAdapter.h",
             "if (syntax.specialization_arg_is_value(index)) {",
             "if (false && syntax.specialization_arg_is_value(index)) {"),
            ("adapter_dependent_name", "CanonicalTypeAdapter.h",
             "if (syntax.has_dependent_name_type()) {",
             "if (false && syntax.has_dependent_name_type()) {"),
            ("adapter_dependent_name_kind", "CanonicalTypeAdapter.h",
             "if (base_kind != CanonicalTypeKind::DependentName &&\n"
             "\t\t\tbase_kind != CanonicalTypeKind::DependentTemplateMember &&\n"
             "\t\t\tbase_kind != CanonicalTypeKind::DependentMemberAlias) {",
             "if (base_kind == CanonicalTypeKind::DependentName ||\n"
             "\t\t\tbase_kind == CanonicalTypeKind::DependentTemplateMember ||\n"
             "\t\t\tbase_kind == CanonicalTypeKind::DependentMemberAlias) {"),
            ("adapter_cv", "CanonicalTypeAdapter.h",
             "auto id = table.builtin(builtin);\n\tid = table.qualify(id, syntax.cv_qualifier());",
             "auto id = table.builtin(builtin);\n\tid = table.qualify(id, CVQualifier::None);"),
            ("adapter_array_order", "CanonicalTypeAdapter.h",
             "for (size_t index = dimensions.size(); index-- > first_dimension;)",
             "for (size_t index = first_dimension; index < dimensions.size(); ++index)"),
            ("adapter_array_binding", "CanonicalTypeAdapter.h",
             "auto id = table.builtin(builtin);\n"
             "\tid = table.qualify(id, syntax.cv_qualifier());\n"
             "\tconst CanonicalTypeImport shaped = applyCanonicalPointerArrayReference(table, id, syntax, context, has_ordinary_array, has_pointee_array);",
             "auto id = table.builtin(builtin);\n"
             "\tid = table.qualify(id, syntax.cv_qualifier());\n"
             "\tconst CanonicalTypeImport shaped = applyCanonicalPointerArrayReference(table, id, syntax, context, has_ordinary_array, false);"),
            ("adapter_parameter_decay", "CanonicalTypeAdapter.h",
             "has_ordinary_array && context == CanonicalTypeImportContext::FunctionParameter &&",
             "has_ordinary_array && context == CanonicalTypeImportContext::Exact &&"),
            ("adapter_function_pointer", "CanonicalTypeAdapter.h",
             "if (syntax.category() == TypeCategory::FunctionPointer || !syntax.pointer_levels().empty() || hasPointerOnlyOrderedDeclarator(syntax)) {",
             "if (false && (syntax.category() == TypeCategory::FunctionPointer || !syntax.pointer_levels().empty() || "
             "hasPointerOnlyOrderedDeclarator(syntax))) {"),
            ("adapter_function_param_decay", "CanonicalTypeAdapter.h",
             "if (context == CanonicalTypeImportContext::FunctionParameter) {\n"
             "\t\tconst CanonicalTypeNode outer = table.node(table.withoutTopLevelQualifiers(id));",
             "if (false && context == CanonicalTypeImportContext::FunctionParameter) {\n"
             "\t\tconst CanonicalTypeNode outer = table.node(table.withoutTopLevelQualifiers(id));"),
            ("adapter_enum", "CanonicalTypeAdapter.h",
             "if (syntax.category() == TypeCategory::Struct || syntax.category() == TypeCategory::Enum) {",
             "if (syntax.category() == TypeCategory::Struct) {"),
            ("adapter_unstructured_signature", "CanonicalTypeAdapter.h",
             "\t\t: importCanonicalFunctionComponentFromProjection(\n"
             "\t\t\ttable,\n"
             "\t\t\tsignature.return_type_index,\n"
             "\t\t\tsignature.return_pointer_depth,\n"
             "\t\t\tsignature.return_reference_qualifier,\n"
             "\t\t\tCanonicalTypeImportContext::Exact)",
             "\t\t: CanonicalTypeImport{{}, CanonicalTypeImportStatus::UnmigratedCallable}"),
            ("adapter_dependent_noexcept", "CanonicalTypeAdapter.h",
             "if (signature.noexcept_expression.has_value() && !signature.dependent_noexcept) {\n"
             "\t\treturn {{}, CanonicalTypeImportStatus::Unresolved};\n"
             "\t}",
             "if (signature.dependent_noexcept) {\n"
             "\t\treturn {{}, CanonicalTypeImportStatus::Unresolved};\n"
             "\t}"),
            ("adapter_template_parameter", "CanonicalTypeAdapter.h",
             "if (!syntax.has_template_parameter_decl()) {\n"
             "\t\treturn {{}, CanonicalTypeImportStatus::Unresolved};\n"
             "\t}",
             "if (false && !syntax.has_template_parameter_decl()) {\n"
             "\t\treturn {{}, CanonicalTypeImportStatus::Unresolved};\n"
             "\t}"),
            ("adapter_template_specialization", "CanonicalTypeAdapter.h",
             "if (syntax.has_template_specialization()) {\n"
             "\t\tCanonicalTypeTransaction transaction(table);\n"
             "\t\tconst auto imported = importCanonicalTemplateSpecialization(table, syntax, context);",
             "if (false && syntax.has_template_specialization()) {\n"
             "\t\tCanonicalTypeTransaction transaction(table);\n"
             "\t\tconst auto imported = importCanonicalTemplateSpecialization(table, syntax, context);"),
            ("adapter_member_object_pointee", "CanonicalTypeAdapter.h",
             "const CanonicalTypeImport imported_pointee = importCanonicalTypeImpl(\n"
             "\t\t\ttable, syntax.member_object_pointee(), CanonicalTypeImportContext::Exact);",
             "const CanonicalTypeImport imported_pointee = {owner, CanonicalTypeImportStatus::Supported};"),
            ("aggregate_peak", "ArenaAccounting.h", "stats_.peak_bytes = stats_.current_bytes;",
             "stats_.peak_bytes += stats_.current_bytes;"),
        ):
            directory = OUTPUT / name
            directory.mkdir(parents=True, exist_ok=True)
            for sibling in PROJECT_FILES:
                text = read_text(ROOT / "src" / sibling)
                if sibling == header:
                    if text.count(before) != 1:
                        raise RuntimeError("mutation anchor changed: " + name)
                    text = text.replace(before, after)
                write_text(directory / sibling, text)
            jobs.append((name, directory, 1))

        jobs.append(run_template_owner_tag_mutation())
        run_jobs(jobs, pristine, workers)


if __name__ == "__main__":
    try:
        main()
    except Exception as error:
        # Keep the same RESULT sentinel used by the other architecture gates so
        # CI logs and agents can tell a rejected mutation from a passing run.
        print(f"RESULT: FAILED - canonical adapter and mutation checks: {error}")
        raise
    print("RESULT: OK - canonical adapter and mutation checks passed")
