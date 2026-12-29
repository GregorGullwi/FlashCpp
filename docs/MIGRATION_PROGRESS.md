# Front-end migration progress

This is the handoff for agents continuing the migration. The
[rearchitecture plan](2026-08-24-front-end-rearchitecture-plan.md) is
authoritative for the design, boundaries, and exit criteria. This file records
the current boundary state, supported coverage, and validation contract;
per-commit history belongs in git and the regression suite. Unresolved gaps are documented
only in [KNOWN_ISSUES](KNOWN_ISSUES.md); link there instead of restating them.

## Next boundary: 3B ABI gaps (Gate 1 still open)

Boundary 3A is complete. See [Boundary 3B implemented coverage](#boundary-3b-implemented-coverage)
for the current COFF and Itanium support.
Gate 1 still tracks the
[remaining ABI compatibility paths](KNOWN_ISSUES.md#remaining-boundary-3b-mangling-paths).
Boundary 4 semantic-result bridges are landing iteratively and must consume
published result slots. Mangled names must stay
byte-for-byte clang/MSVC on the pinned corpora and parse-order independent.

The [class-template value checklist](#class-template-value-checklist) tracks the migration from ABI encoding to specialization identity.

Conversion planning now consumes the source value category published on
`SemanticExprInfo`; type-level callers without an expression node pass an explicit
category after peeling the legacy marker, and no marker stripping remains in the
planner body. `getExpressionTypeQuery` consumes the published expression result for every
normalized expression shape without synthesizing a value-category reference marker; it
fails closed for an unpublished or rolled-back slot. Normalized literals publish their
canonical type, raw non-`ExpressionNode` literals fail closed, and qualified static members
publish their resolved declaration shape as an `ExprId`-keyed fact so parser-facing queries
keep declarator details without bypassing publication authority;
value-category consumers apply sema's published category explicitly through
`ParserSemanticServices::getExpressionTypeWithCategory` and
`getForwardingDeductionType`. All `*FromLowering` query bridges are deleted;
AST-to-IR, parser, constexpr, and templates use the same semantic queries. Constant-expression operands,
member-call receivers and cast operands publish their sema-derived types and categories in the pinned
`SemanticExprInfo` arena before constexpr queries read them; untypable shapes fail closed. The narrow
publication path resolves a qualified id-expression naming a non-static data member in an unevaluated
operand. Template substitution publishes a receiver's type and value category into the pinned
`SemanticExprInfo` arena before member overload resolution and receiver rebinding; both consumers read
that published result.

Boundary 4 publishes semantic expression results through a pinned `ExprId`-keyed
arena in `FrontendContext`; the pointer-keyed syntax-handle bridge only maps an
expression variant address to a result ID and stores no semantic state. The
result arena is the sole authority for expression type, category, cast,
addressability, and published facts. The arena and its slot journal are enlisted
in `FrontendScratchTransaction`, with count-based rollback for records, handle
rewrites, in-place slot refreshes, binary-operation facts, and in-place
`StructTypeInfo::member_functions` attachment snapshots. Speculative
constant-expression probes issued by template substitution, the pending-root
normalization they trigger, constructor-template candidate probes,
member-template candidate deduction and explicit-candidate probes,
default-template-argument reparses with Parser-owned replay of root-materializing
hard-use defaults, CTAD candidate attempts, semantic member operator[]/binary
operator selection with selected-only replay and lazy receiver materialization,
member-template shape-selection probes, failed lazy member signature probes,
committed lazy-member signature reuse, conversion-function candidate signature
probes with selected-only materialization, and the explicit drains in
function-call substitution are now enlisted in that transaction; the remaining
speculative normalization paths are tracked in
[known issues](KNOWN_ISSUES.md#production-speculative-parsing-is-not-yet-integrated-with-frontend-scratch-transactions).
`test_member_template_candidate_probe_rollback_ret42.cpp`,
`test_conversion_template_probe_rollback_ret42.cpp`,
`test_lazy_member_materialization_rollback_ret42.cpp`, and
`test_conversion_template_member_pointer_identity_ret42.cpp` guard the
mixed-width, record, template-owner, member-pointer, repeated-probe and
declaration-order behavior, while
`test_conversion_template_unresolved_member_pointer_owner_e1704.cpp` pins
clean rejection of unresolved member-pointer owners. `FrontendContextTests` pin
probe rollback counts for rejected deduced/explicit member-template candidates,
ambiguous and rejected hard-use defaults, failed non-type/`typename`
default-argument reparses, selected signature reuse, `Definition` body
materialization, non-template preference and no-template paths, lazy-member
signature-cache/registry rollback, deferred front root publication and token
restoration (including nested checkpoint token saves), pointer-keyed query-cache
address reuse and surviving-key invalidation, ODR-use and cast-info rollback,
nested normalization-marker rollback, struct participation/readiness/codegen-ready
rollback, pending receiver-call/copy-init annotation restoration including
discarded owning-function validity, required hard-use replay across outer
rollback, cached repeats, nested commits and multiple defaults, and
transaction-safe registry clearing.
Throw operands publish their canonical type before lowering.

IR lowering no longer resolves name-based global lvalue metadata for reference
returns. Semantic results publish addressability for namespace globals, static
data members, unqualified globals, and function-local statics; qualified lowering
uses one designator path, and reference returns consume explicit address temps.
Aggregates and arrays keep their established designator lowering.

In-class member bodies are inline functions, so IR lowering emits them only for
classes this translation unit ODR-uses. The deferral covers virtual and
non-virtual member functions, explicit and implicit constructors, destructors,
assignment operators, and the special members of function-local classes. A
class named only as a pointer-to-member owner, only as an unused inline body, or
only as an unconstructed function-local class contributes no constructor,
vftable, or RTTI. When a member body is compiled for a class, the same pass
requests every primary and secondary vftable slot body in its hierarchy, and an
object definition requires its complete-object vftable. Throw operands and
catch-by-value parameters request the same-type constructor the backend copies
with, and semantic analysis diagnoses a deleted or inaccessible winner of that
selection at the throw expression or handler parameter. Backend lowering starts
from an empty `TempVar` metadata map instead of inheriting the last lowered
function's entries, which previously made earlier functions' identically
numbered temporaries order-dependent. Remaining gaps are tracked in
[known issues](KNOWN_ISSUES.md).

## Class-template value checklist

Steps 1–3 establish a single converted value for Boundary 3B. Steps 4–6
complete the handoff to [Boundary 6](2026-08-24-front-end-rearchitecture-plan.md#architecture-boundary-6-template-identity-arguments-and-environments).
Apply step 7 throughout. Check off each step when its exit criterion holds.

1. [x] **Unify scalar imports.** Syntax stamping uses the class binding
   conversion when it precedes materialization. Materialized types and partial
   specialization restamping consume the published value. The regression
   checks that both orders yield the same specialization ID in one context
   and that integer zero and a typed null pointer remain distinct.
2. [x] **Centralize binding.** Class instantiation shares one resolved primary
   across defaults, partial specialization selection and owner publication.
   Full specializations preserve their declared arguments. Aliases, construction
   placeholders and substituted arguments use the same destination conversion.
   Enclosing class environments use the published primary ID when available.
3. [x] **Enforce invalidation and lifetime.** Normalization and substitution
   clear the old binding when replacing a value. The canonical table checks
   each published value's index and generation. Rollback preserves earlier
   bindings and invalidates the discarded suffix, even after slot reuse.
4. [x] **Remove unbound integral reconstruction.** Dependent class placeholders
   bind concrete values against the resolved primary. Stored scalar arguments
   require a published binding, including integer zero. An unbound projection
   cannot supply canonical value identity.
5. [ ] **Migrate specialization keys together.** Matching, equality, hashing
   and instantiation caches must agree. Equivalent converted arguments must
   reuse one specialization. Distinct declaration targets must stay separate.
   Exact and partial selection gate a flat match on the context-owned canonical
   identity when both sides publish one, and a rejected exact match now has a
   context-owned identity-keyed replacement lookup. The class-template
   instantiation cache uses only the canonical specialization TypeId when a
   concrete request has a supported key. Primary, partial and exact results
   bypass flat publication on that path. Generated-name candidates are checked
   against the cached result or their published identity. Regressions cover
   conflicting flat entries, rollback and same-named primaries in both orders.
   Friend checks use the published primary and arguments. Exact lookup checks
   the identity registry and validates parsed definitions with their converted arguments.
   Type arguments now import with their full pointer depth, so the
   declaration registry keeps `identity<int*>` distinct from `identity<int>`.
   Ordinary pointer arguments retain depth and per-level cv in canonical
   cache keys, including pointers to nested template specializations during
   generated-name validation.
   Cache keys and generated-name validation preserve base cv, pointer depth, per-level cv and lvalue or rvalue references, including when the base is another specialization.
   Member type import reapplies the declarator to a resolved class specialization
   so arrow access retains its pointee.
   Exact lookup now consults the context-owned identity registry before the flat
   specialization map, a canonical cache miss is authoritative for keyable
   requests instead of falling through to the flat instantiation entry, and
   those requests keep cycle/completion state in the context. The process-global
   `InstantiationQueue` is now deleted: unkeyable requests use a journaled
   flat-key in-flight set in `ContextSpecializationRegistry`, so cycle state is
   context-owned for both keyable and unkeyable shapes and the dead completion
   queue has no reader. Keyable requests no longer write a flat
   `TemplateInstantiationKey` mirror at either class commit site or in
   `instantiate_full_specialization`, and a keyable exact specialization now
   publishes only to `ContextSpecializationRegistry`; a flat
   `SpecializationKey`/`TemplateInstantiationKey` entry is written only for the
   documented unkeyable shapes. Source inventories ratchet the remaining flat
   write sites (`specialization_mirror_write_inventory.tsv`) and every remaining
   read or write of the flat registry maps
   (`flat_template_storage_inventory.tsv`), and native publication/rollback and
   flat-cycle regressions keep the context-owned maps authoritative. The
   process-global `specializations_`/`instantiations_` maps still hold those
   unkeyable compatibility entries and remaining flat consumers still read
   them; generated `$hash`/`$pattern` names can still collide outside the
   namespace-disambiguated full-specialization path. Item 5 stays open until
   those readers migrate and generated names stop colliding.
   A namespace-owned full specialization whose member spelling conflicts with a
   distinct primary now derives its generated label from the resolved primary's
   qualified spelling instead of the unqualified instance-key stem, so
   same-spelled, same-argument specializations in different namespaces no longer
   share one type-map row or static-member symbol. The label stays
   non-authoritative: canonical specialization identity still decides lookup,
   selection and caching. An identity-less row still upgrades in place without
   a conflict, preserving self-referential exact-specialization initializers.
   The reversed-order `_ret0` regression with identical spelling and arguments
   across two namespaces is load-bearing; its header records the mutation
   contract, and a native regression plus architecture guard reject dropping
   the primary or the identity comparison.
   The remaining use/member generated-name paths are now narrowed. A member
   template declared inside a concrete class-template specialization keeps the
   owner-qualified generated label, so two enclosing specializations that each
   declare the same member name no longer share one type-map row. The new
   `test_member_owned_generated_name_identity_ret0.cpp` covers two enclosing
   specializations, mixed native widths and struct arguments, namespace-owned
   same-named primaries, reversed use order, a partial member pattern and a
   value argument; a native regression adds owner distinction, rollback and
   context isolation. New architecture guards reject a bare member stem and a
   demoted partial-pattern environment, each verified to fail on its bypass. The
   non-vacuity evidence is a temporary bypass build that removed only the
   concrete-owner early return: `second_owner` collapsed to 11 and
   `static_assert(first_owner == 11 && second_owner == 22)` failed, while the
   branch present yields 22. Both the stem and the expectation guard fail on
   their own bypasses.
   Canonical identity (`TemplateDeclId`, converted argument links, owner
   `TypeId` for members) stays authoritative for lookup, selection and equality
   where keyable; for identity-less member-owned requests the owner-qualified
   label only disambiguates the flat instantiation cache key. Use-time
   generated-name validation now resolves the enclosing primary from published
   declaration identity instead of stripping a `$hash` suffix. Every stamp site
   passes its resolved primary explicitly to `TypeInfo::setTemplateInstantiationInfo`
   (no default parameter), so a dependent or in-flight class-template owner
   publishes its primary `TemplateDeclId` on the `TypeInfo` row even without a
   declaration node; a completed owner publishes it on its declaration node.
   The fallback recovers the declared primary pattern through `TemplateDeclTable`
   and walks its deferred bases, qualifying the unqualified base name with the
   deferred base's published definition namespace. An owner with no published
   primary fails closed. The inherited-member regression
   `test_template_dependent_base_member_template_static_value_ret0.cpp` stays
   green, and `test_dependent_owner_inherited_member_identity_ret0.cpp` proves
   the fix: same-spelled owners in three namespaces used to collapse to the
   first namespace's member value and now resolve their own; a second regression
   exercises a partial-specialization stamp path. A native regression covers
   field-first publication, distinct same-named owners, mixed widths and pointer
   arguments, reversed order, and rollback plus isolation of the context-owned
   specialization registry; the new `TypeInfo` field's rollback uses the separate
   process-global legacy type journal and is covered by its own native test. A
   behavioral mutation that ignores the published primary is rejected. The
   dollar-inventory ratchet drops from 16 to 15. The earlier
   `StructTypeInfo::base_classes` spelling branch of the inherited-member owner
   fallback is now retired: a concrete base specialization's published primary
   `TemplateDeclId` supplies the enclosing `OwnerId`, the member primary is
   resolved through `findPrimaryClassTemplate` inside that owner, and an
   unstamped base fails closed. Same-named base families under distinct
   namespace owners keep distinct inherited members; native regressions cover
   mixed widths/structs/pointers, reversed order, rollback and separate tables,
   and the source regression covers the observable behavior. The spelling
   deciding lookup is ratcheted at zero and guarded, with a behavioral mutation
   rejected by the native harness. `InstantiationQueue` and its process-global
   flat key are retired; unkeyable cycle state is a journaled flat-key set in
   `ContextSpecializationRegistry` with native rollback/isolation coverage, a
   flat-storage access inventory and a queue-reintroduction guard. Item 5
   remains open: the flat `TemplateRegistry::specializations_`/`instantiations_`
   maps, the name-keyed partial-pattern fallback plus AST-address lazy-member
   keys still need migration, and the dependent owner's arguments still cannot
   compose concrete canonical values.
   [Implementation plan](2026-12-13-specialization-key-migration-plan.md)
   and [remaining gaps](KNOWN_ISSUES.md#specialization-selection-still-depends-on-the-flat-registry-key).
6. [ ] **Retire transitional storage.** Remove redundant source projections
   once canonical arguments own identity. Verify that no consumer reconstructs
   identity from source spelling or a flattened type index.
7. [ ] **Guard each change.** Add regressions before implementation. Verify
   that deliberately bypassing publication or invalidation fails the
   architecture checks. Compare Itanium and COFF symbols and call relocations
   with Clang in the existing ABI suites, including reversed declaration order.

### Plan for dependent destinations

For `template<class T, T* P> struct Box`, the binder matches the registered
type parameter within the same fixed parameter list. It defers a null
argument while `T` is dependent and applies the pointer declarator once
`T` is a concrete primitive. Syntax and materialization share this conversion.
The remaining work covers more complex destinations.

1. Preserve the resolved primary and parameter position, the canonical
   dependent qualifier and member chain, and the argument's source `ExprId`
   in its defining environment. Keep pack elements grouped by parameter.
2. On substitution, resolve the owner and aliases, then convert the argument
   against the concrete destination. If it still depends on a parameter,
   retain the dependent form. Report failed conversions through the caller's
   substitution or diagnostic path. Never substitute integer zero for a
   missing binding.
3. Publish the converted value in the consuming context. Only that table
   can resolve its handle. Use the resulting canonical value for concrete
   identity and ABI encoding. Keep generation numbers out of keys and names.
4. Compare direct and deferred instantiations in both orders. Require equal
   canonical IDs within a context, distinct pointer types for different
   pointees, and matching symbols on each ABI. Include an invalid conversion
   and a speculative substitution that rolls back before retry.

## Boundary 3B implemented coverage

This section tracks supported ABI cases. Closing [Boundary 3B](2026-08-24-front-end-rearchitecture-plan.md#architecture-boundary-3b-abi-conforming-mangling)
also requires removing proprietary `$hash` names and spelling recovery, then
verifying parse-order independence and cross-translation-unit identity.

### COFF callables and special members

Canonical COFF callable and class-template parameter encoders consume published
declarations, owners, and argument `TypeId`s. MSVC tracks name and parameter
back-references in the symbol and in each template-id. Function-template ids encode the
selected primary as `??$Name@Args@`, including explicit type specializations,
implicit free and member instantiations, expanded packs, integral-like values,
integral `auto` values, and `auto` values of type `decltype(nullptr)`. Free and
member operator templates use MSVC operator codes; conversion templates use
`?B` with the conversion target in the result type. Free-operator candidate
selection probes signatures before materializing the selected body.
Function and class templates share the encoding for explicitly typed null
member pointers. Data-member pointers select `-1` or `0` from the owner's published
polymorphism and virtual-base facts. Null member-function pointers use `0`,
as do explicitly typed null object and function pointers in class templates.

COFF class-template owners use the same published targets as Itanium for
direct address arguments. Ordinary namespace objects and functions and public
non-virtual methods embed a decorated name in the template-id's back-reference
scope. Data-member arguments use the published field's byte offset. The COFF
corpus pins constructor names, parameter types and call relocations.

Concrete class-template specializations use canonical COFF owners for
constructors, destructors, and assignments. Virtual assignment definitions,
vtable entries, and secondary adjustor thunks use `??4`. Constructor templates
encode type and integral-like arguments, integral and nullptr `auto` values,
explicitly typed null member pointers, and a single deduced type or value pack.
Snapshot bindings preserve the pack's parameter kind and empty-pack marker
independently of enclosing class arguments. For class owners with a trailing
integral pack, each expanded argument has its own published value. COFF uses
these values in constructors, parameter types and call relocations.
Constructors with virtual bases emit one `??0` symbol with the hidden
most-derived initialization flag.

COFF destructor bodies share canonical owners and access/virtuality qualifiers.
For virtual bases, `??_D` destroys the shared bases after the `??1` base-subobject
body. Definitions, direct calls, vtable references, throw metadata, and unwind
cleanups use the same variant selection. Deleting destructors use `??_G`/`??_E`;
polymorphic scalar deletion dispatches through the vtable, and vector deletion
destroys array elements in reverse and frees the allocation. Primary and
secondary slots, including indirect non-virtual and virtual-base slots, select
the derived deleting destructor with cumulative receiver adjustment. Ordinary
virtual functions also have secondary thunks. Static initialization publishes
most-derived vptr relocations for indirect non-virtual bases.

Ordinary COFF allocation and deallocation call the global MSVC operators.
Implicit destructors are emitted for heap deletion, automatic objects, and
throwing-constructor cleanup when members or bases are non-trivial. Construction
cleanup tracks completed bases and constructor-initialized members. Itanium's
complete/base constructor bodies own separate cleanup actions; MSVC tracks
virtual bases when initializing the complete object. Windows C++ cleanup funclets
preserve the unwinder's nonvolatile registers around destructor calls. COFF
exception metadata distinguishes named namespace-scope enums.

### Data symbols

COFF and Itanium namespace/global variables, static data members, and variable
templates encode from published declaration, owner, declared-type, and
converted-template-argument identity. Explicit asm names and C language linkage
keep their direct symbol names instead of entering C++ data mangling. Namespace
and nested namespace chains, plain and class-template owners, alias-owned and
unmaterialized-owner shapes, scalars of multiple native widths, records,
pointers, references, qualified and multidimensional arrays, pointer-to-array
data, function pointers, and member pointers all use the canonical encoders.
Variable templates publish their primary declaration and canonical
specialization, including template-type arguments, template-template arguments
resolved to a published class-template or alias-template primary under its
declared namespace, plain class, or concrete class-template specialization
owner, and owner specializations. A template-owned primary (a member alias or
member class template of a class-template specialization) is carried on the
canonical argument link together with the concrete enclosing specialization
TypeId, so both the Itanium and MSVC encoders rebuild the outer arguments from
published identity instead of a spelling. Verified Clang/MSVC ABI behavior
mangles an alias template-template argument with the alias template name (MSVC
prefixes `$$Y`), not the aliased class-template primary; GCC canonicalizes to
the target. The canonical argument link therefore stores the published alias
`TemplateDeclId` and both encoders emit the published alias declaration name;
plain-class member class-template and member alias-template arguments now parse
and publish through the same owner/declaration identity path. Template-template
argument candidate selection consults enclosing class/template scopes and
published declarations through `TemplateDeclTable` before any legacy registry
fallback in the existing parser path; the parser probe restores and discards
its token checkpoint on every failure path. Qualified and global-qualified
owner paths resolve from the global namespace through published namespace and
class identities, so a missing global owner fails closed instead of falling
back to a same-named namespace member; inherited base-class alias and class
templates are found through each base's recorded `TypeIndex`, never an
unqualified spelling lookup. Template-template arguments carry their published
`TemplateDeclId` hint through `TemplateArgInfo`, substitution snapshots,
function/member/lazy body replay, identifier and call substitution, alias/type
materialization, class-template member types, and primary template-template
base instantiation, so same-spelled namespace aliases cannot override the
published argument. Member variable-template
definitions activate their own template parameters, preserving enclosing
parameters, while parsing the type and initializer, so a template-template
parameter such as `TT` in `sizeof(TT<U>)` remains a dependent placeholder
instead of probing primary class-template lookup. MSVC data
encoding uses the storage/access kind, then applies the data-object trailing
qualifier and pointer/reference/member-pointer and array rules with
qualification carried on canonical array elements. Both encoders consume
canonical template-template links: Itanium writes the template name with the
same substitution candidates as a template-id prefix, and MSVC writes the
template name with the declaration tag (`$$Y` for alias templates).
Unnamed-namespace namespace data and namespace-owned variable templates also
encode canonically on COFF: the owner publishes a translation-unit-specific
`?A0x<hash>` source-name component derived from the primary source path, and
the data symbol uses the translation-unit-local binding carried on
`GlobalDataBinding`, including on the `SelectAny` COMDAT path. The same component
is spelled for an unnamed-namespace class owner when that class appears in an
encoded data type or a variable-template argument, matching the native ABI. The
hash follows the source path spelling and is implementation-defined in MSVC,
Clang and FlashCpp alike; local binding, not the hash, is what prevents
cross-translation-unit collisions.
Unpublishable shapes fail closed to the compatibility path;
both the MSVC and Itanium data entry points convert encoder `InternalError`
failures into an empty compatibility result. IR lowering claims the canonical
emission name across template static members, inherited static definitions, and
global variable-template definitions, so repeated materializations emit one
storage definition instead of duplicate global symbols. The owner identity
survives `TemplateArgInfo` copies, participates in converted-argument equality
and hashing, and is applied by every template-argument stamping path; an owned
primary never degrades to a spelling-only qualified name. Deduction from a
concrete member-template instantiation stamps the enclosing specialization from
that instantiation's canonical import, so two different owners keep distinct
specialization keys. Itanium gates also validate the concrete owner chain before
encoding, and the canonical mutation guard rejects a link that drops its owner
payload.

The COFF corpus pins forward and dependency-preserving reversed declaration
groups in `tests/abi_coff/data_symbols*`, including namespace/global/member
variable templates whose template-template arguments select same-named class
and alias templates from different scopes, alias-to-specialization arguments,
plain-class member class-template and member alias arguments, global-qualified
single-name alias selection over a same-named namespace alias, and mixed native
widths and records; the reversed fixture declares the alias templates before
the variable-template declarations it reverses. The Itanium corpus
`tests/run_abi_data_symbol_mangling_test.sh` checks the same two orders
byte-for-byte against clang, including `extern "C"` and explicit asm data.
`tests/test_canonical_data_symbol_identity_ret0.cpp` exercises mixed widths,
records, aliases, static members, and variable templates at runtime across two
scopes with reversed declaration groups and verifies writes through alias-owned
addresses and cross-scope isolation.
`tests/test_coff_anonymous_namespace_data_ret0.cpp` checks runtime storage
identity and values for unnamed-namespace scalars of several widths, a record,
nested unnamed namespaces, an unnamed namespace inside a named one and variable
templates, and checks that a same-spelled variable in a named namespace keeps a
distinct address. `tests/multi_tu/anonymous_namespace_data_ret0` links two translation
units with identically named unnamed-namespace data and different values; both
units must read their own storage. `tests/run_msvc_coff_mangling_test.py`
compares decorated data names with Clang modulo the implementation-defined TU
hash for each of those shapes, including a record and a pointer to a record in
an unnamed namespace and a variable template instantiated with that record, and
asserts local COFF binding and distinct hashes across translation units.
Static data members of unnamed-namespace classes now use the same published
`?A0x<tu-hash>` owner chain on COFF: plain and nested classes, class-template
specializations, scalar static member variable templates, scalar class-owned
variable-template arguments, unnamed namespaces inside named scopes, and
same-named owners in distinct scopes; class-typed variable-template arguments
still take the compatibility `$hash` path. `tests/test_coff_anonymous_class_static_member_ret0.cpp` checks
mixed native widths, a record payload, a nested class, a class template, a
static member variable template and a named-namespace control with distinct
storage; `tests/test_coff_anonymous_class_static_member_reversed_ret0.cpp`
covers reversed accessor declaration/use order and same-named owners in separate
named scopes. Those two C++ regressions are reverse-order and intra-TU storage
identity guardrails: canonical decoration and translation-unit-local COFF binding
are pinned by the symbol-level ABI checks and the two-translation-unit fixture
below, which would collide on pre-fix external COMDAT bindings.
`tests/multi_tu/anonymous_class_static_member_ret0` links two
translation units with identically named unnamed-namespace class static data,
nested classes, class-template static members and static member variable
templates, verifying each unit reads its own values. The COFF corpus check
compares all decorated data names against Clang modulo the TU hash, pins the
normalized `?A0x` symbol multiset, and asserts local binding and distinct hashes
across translation units; the Itanium
data-symbol corpus adds a byte-for-byte local-symbol comparison for unnamed-
namespace plain/class-template static members, an unnamed-namespace variable
template and a named-scope unnamed-namespace class static member.
Itanium static data members of plain nested classes in unnamed namespaces now
encode the published declaration-owner EntityId chain as canonical `Record`
components under the root owner's anonymous-namespace path, so `12_GLOBAL__N_1`
appears once for each unnamed namespace along the path and never a compatibility
`Outer::Inner::tag` spelling. Pure static-member declarations inside
uninstantiated class-template patterns (including their plain nested classes)
no longer allocate placeholder storage; instantiated definitions emit the
canonical symbol. `tests/test_itanium_anonymous_nested_class_static_member_ret0.cpp`
covers mixed native widths, a record payload, multiple nesting levels, nested
and named-scope unnamed namespaces, a class-template owner and a named-namespace
control with distinct storage.
`tests/test_itanium_anonymous_nested_class_static_member_reversed_ret0.cpp`
covers reversed accessor declaration/definition/use order and same-spelled
owners in distinct scopes. `tests/multi_tu/itanium_anonymous_nested_class_static_member_ret0`
links two translation units with identically spelled unnamed-namespace nested
class data and distinct values. The Itanium data-symbol corpus pins nine
byte-for-byte local symbols against Clang in both declaration orders, covering
plain nested classes, nested unnamed namespaces, named-scope unnamed namespaces,
same-named owners in different named scopes and class-template owners.
`tests/test_canonical_variable_template_template_arg_ret0.cpp` covers
same-spelled wrapper templates in reversed declaration and use orders,
global-versus-namespace unqualified selection, member variable templates and
class-template-owned variable templates, and rejects pointer aliasing between
distinct specializations.
`tests/test_canonical_alias_template_template_arg_ret0.cpp` covers same-named
alias template-template arguments across two scopes with reversed declaration
and use orders, alias targets of different widths and records, alias-to-
specialization arguments, plain-class member alias and class-template
arguments, distinct alias and target addresses, and member variable templates;
volatile runtime reads verify the scalar width, binder, and member values, while
record-typed variable-template addresses are checked without reading values
(which remain a documented pre-existing gap).
`tests/test_canonical_template_owned_template_arg_ret0.cpp` covers member alias
and member class-template arguments of class-template specializations with
different outer argument widths, same-named owners in two scopes with reversed
declaration and use orders, class-template-owned variable-template static
members, and distinct scalar addresses; scalar reads verify the concrete
specialization identity while record-typed variable-template addresses are
checked without reading their zero-filled values. The canonical unit test in
`tests/FlashCppTest/FlashCppTest/CanonicalTypeTests.cpp` pins both ABI spellings
for a template-owned alias primary. The COFF corpus
`tests/abi_coff/data_symbols*` and the Itanium corpus
`tests/run_abi_data_symbol_mangling_test.sh` add template-owned alias and
class-template arguments in forward and reversed declaration orders and compare
byte-for-byte with Clang/MSVC. Unqualified `Owner<Args>::Alias` and
`Owner<Args>::Inner` spellings inside the declaring namespace now resolve the
owner primary through published declaration identity scoped to its declared
namespace and anchor the concrete owner specialization without touching the
published lookup override; `<` / comparison-chain disambiguation stays intact.
`tests/test_canonical_unqualified_template_owned_template_arg_ret0.cpp` verifies
distinct runtime values and addresses for mixed native widths, structs,
same-named owners in two scopes and reversed declaration orders, alongside
comparison expressions in template-argument lists;
`tests/test_canonical_global_qualified_template_owned_argument_ret0.cpp` and
`tests/test_canonical_global_qualified_template_owned_argument_missing_e1901.cpp`
pin global-qualified owner scoping against a same-named namespace member.
Multi-segment template-id owner chains now resolve each intermediate owner
specialization through its canonical enclosing specialization identity and
publish the terminal member from the nested owner's primary, so nested
member-template instantiations no longer need flat `$hash` keys to carry their
outer arguments. `tests/test_canonical_nested_template_owned_argument_ret0.cpp`
covers `Outer<int>::Inner<char>::Alias` where `Outer<int>` also publishes
`Alias`, mixed native widths and structs, reversed declaration/use orders, and
same-named owners in separate scopes;
`tests/test_canonical_deep_nested_template_owned_argument_ret0.cpp` exercises a
three-segment owner chain under the normal process stack, and
`tests/test_canonical_nested_template_owned_argument_missing_e1901.cpp` pins
fail-closed behavior for a missing terminal member. Both ABI corpora pin the
additional unqualified-owner and multi-segment nested-owner alias data symbols
against Clang/MSVC in forward and reversed orders. The explicit-name and
same-arity owner-order regressions pin direct C/asm symbols and reversed
specialization materialization. `tests/test_canonical_member_template_argument_shadowing_ret0.cpp`
covers same-named outer namespace versus enclosing class member templates and
aliases, global-qualified `::` lookup bypassing namespace/class shadowing,
inherited base-class alias and class templates shadowing namespace templates,
`TT<T>::value` variable templates, function-template and lazy/member replay,
alias and member-type materialization, template-template base materialization,
qualified and global-qualified inherited alias/class-template lookup, and
class-template members that stay fail closed for canonical publication;
`tests/test_canonical_global_qualified_template_template_argument_missing_e1605.cpp`
pins the fail-closed global-qualified missing-owner diagnostic with only a
namespace-scoped `Owner::W` present, and
`tests/test_canonical_deep_template_template_argument_ret0.cpp` exercises a
sixteen-level nested template-template argument list under the normal process
stack. Native tests cover hint precedence and invalid-hint rejection in
`tryResolveConcreteTemplateTemplateArgument`, global-rooted multi-component
resolution with global/namespace shadowing, and inherited-base member lookup.

### Itanium template owners and arguments

Member functions, including constructors, destructors and assignments, use
published record chains. Class-template specializations contribute the primary
`TemplateDeclId` and canonical arguments. Deferred aliases resolve to the
materialized target and its complete owner chain. The compatibility path
preserves enclosing classes when splitting off the declaration namespace.

**Bound class-template value arguments** carry the converted scalar value from
binding through the template environment to shallow owner composition and
full type import. Both ABI encoders consume that value without consulting
the primary parameter list.

- **Objects** — direct, zero-offset addresses of non-const namespace-scope
  arithmetic variables, identified by their published declarations.
- **Functions** — ordinary free functions with zero or builtin parameters.
  The selected `EntityId` and signature distinguish same-named callbacks across
  namespaces during comparison, hashing, mangling and invocation.
- **Members** — direct fields and ordinary unqualified methods of namespace-scope
  records. Binding checks the destination member pointer type. The encoder
  validates the ordinal against the published field type or method signature.
  Class-template body substitution preserves the qualified member address
  for field access and method pointer initialization. The ABI corpus checks
  constructors and readers for both field and method addresses.
- **Null pointers** — binding preserves the declared type for pointers to builtins
  and namespace-scope records, including
  multiple pointer levels, ordinary callbacks and members. Itanium literals
  preserve pointee and intermediate pointer qualifiers and function signatures.

**Function templates** group arguments by primary parameter, including
mid-list and trailing packs. Free functions encode canonical types (including
member pointers and member-owned specializations), integral and character
values, enums, nullptr, null pointers, deduced and dependent literals.
Literal types drop top-level cv and preserve pointee cv and dependent pointer
wrappers. Deduced parameters retain their declaration prefixes and empty packs.
Ordinary member templates with type parameters validate the selected primary
against the concrete layout. Owner prefixes, arguments and symbolic dependent
signatures share one substitution table and reuse the longest matching prefix.

**Template-template arguments in free functions** encode their published
`<template-prefix>` from the primary `TemplateDeclId` and, for template-owned
members, the concrete enclosing specialization `TypeId`. Namespace class and
alias primaries, qualified and top-level `::` owners, template-owned member
primaries and multi-segment owner chains, mixed native widths, reversed
declaration orders, and template-template parameter packs share the namespace
and type substitution table. The Itanium function-template corpus pins forward
and reversed orders against clang 18, and the runtime regression exercises
calls through those instantiations. Empty template-template packs and
dependent `TT<int>*` or `TTs<int>...` signatures stay on the documented
compatibility fallback.

**Nested constructors and destructors.** Constructor selection uses the
instantiated layout's declaration namespace. In-class destructors, including deferred bodies,
share a concrete declaration and effective bindings across layout, definition
and cleanup in primary instantiations and selected partial specializations.
The latter publish the owner through the lazy nested-type registry.
Translation-unit-local classes without virtual bases emit only local `C2`/`D2`
variants. Named-namespace controls cover complete-object `C1`/`D1`.

### Itanium RTTI and ELF binding

RTTI and vtable names use published namespace and `EntityId` owner chains for
plain and nested classes, `TemplateDeclId` for namespace-owned primaries and
canonical arguments for specializations. Each anonymous namespace contributes
`12_GLOBAL__N_1`, including inside named or anonymous namespaces. Functions,
vtables, RTTI and data use local binding according to owner identity. Static
data members take locality from their class and encode canonical names for
unnamed-namespace class owners, including plain nested-class owners linked
through their published declaration-owner EntityIds.
COFF now honors `GlobalDataBinding` for data symbols, including unnamed-namespace
data; callable, vtable and RTTI locality metadata is still ignored.

The ELF writer prefixes non-unique RTTI name bytes with libstdc++'s `*` marker
while preserving symbol names and public `type_info::name()`. Private secondary
vtables and vptr relocations share a name derived from complete and base
vtable symbols plus subobject offset. Contextual base lookup precedes shared
short-name aliases. Synthetic reference temporaries, string contents,
member-function-pointer descriptors and virtual-base dispatch tables use
local binding when their identity is translation-unit-specific.

### ABI regression coverage

The pinned corpora compare Itanium names and ELF binding with Clang 18 and
COFF symbol bytes with Clang/MSVC. Cases distinguish same-named owners and
address targets, check call relocations and nested construction and cleanup
effects, and cover long-name hashing across definitions, references, exports
and RTTI. Multi-unit cases reverse specialization publication order, link
repeated local definitions and check libstdc++ RTTI equality against a shared
external class.

## Current state

Boundary **3A (canonical types)** is complete on its exit criteria. The
explicit-criteria rollup is **18/79 complete**. Completion means the exit criteria
are evidenced, not that compatibility projections have been deleted; those
readers keep named removal targets and are ratcheted down.

### Explicit exit criteria

The rollup counts these completed criteria:

- Boundary 0 (3):
  - outside-engine diagnostics have a baseline and a boundary-11 removal target;
  - structured diagnostics are test-assertable;
  - fixed-corpus counters and static inventories are visible in CI.
- Boundary 1 (9):
  - IDs cannot be constructed from pointers;
  - discarded scratch bytes are bounded and measured;
  - leaving scope preserves lookup information;
  - a failed `decltype` default-argument reparse, including pending-root
    re-entry, rolls back through a frontend scratch transaction without
    changing committed registries;
  - a failed template-substitution speculative constant-expression probe with
    an active `FrontendContext` likewise rolls back its published expression
    results, handles, slots, facts, and AST roots through a frontend scratch
    transaction;
  - no new semantic table is keyed by `const void*`;
  - initial declaration-merge regressions pass;
  - the legacy allocation guard rejects non-legacy semantic nodes;
  - no new semantic object enters `ChunkedAnyVector`;
  - arena bytes, record counts, string-table bytes, and `InlineVector` spills are
    available as one detached `FrontendContext` telemetry snapshot.
- Boundary 3A (6): pointer-to-member owner/pointee distinction, parser/member-context
  independence (static guards), parse-order and string-table-order independence
  (mutation evidence), flat fields absent from migrated semantic paths (inventory),
  and one structural representation for interleaved declarators.

"Migrated semantic paths" excludes compatibility paths gated on boundary-12 value
carriers and boundary-6 template-argument identity. `tests/architecture/check_flat_reader_paths.py`
checks zero migrated reads and rejects new readers; the 759 remaining compatibility
reads keep named removal targets and only decrease.

Base-specifier parsing carries resolved `TypeInfo` through alias materialization,
member selection and immediate `decltype` resolution. Ordinary classes and full
and partial specializations share concrete template-member selection. Validation
checks the selected type directly, and registration records the same `TypeIndex`
on the declaration and layout. The layout regression distinguishes a selector
from its larger member alias target and includes a dependent replay control.

Class instantiation returns a declaration for AST processing separately from
the selected class `TypeIndex`. The registry records that index with the cached
declaration for primary, partial and exact specializations. A cache hit can
therefore supply the base type without emitting a second declaration or
reconstructing default arguments in the base parser. The regression covers
same-named templates in different namespaces, omitted and explicit defaults,
alias forwarding and dependent replay. A second case explicitly instantiates
a class after its use as a base has already populated the cache.

Canonical inheritance is published as `TypeId` class-base schemas, including the
finalized ABI virtual-base table. Publication is transactional and rejects
conflicting order, duplicate targets, and self edges. AstToIr derived-to-base
address/pointer adjustments, explicit `static_cast` lowering, and IRConverter
validation consume `tryFindPublishedVirtualBaseIndex` and fail closed when a
virtual conversion has no published entry. `DerivedBaseConversionInfo` carries
only the relation kind; runtime and constructor offsets use
`tryFindPublishedDerivedBaseOffset`, which requires the canonical class graph and
fails closed when either endpoint cannot be imported. Non-null object and
function pointer specialization arguments carry their published target EntityId
and function signature, and non-null member pointers carry their canonical
member value, so bases such as `Base<&global>`, `Base<&function>`, and
`Base<&Class::member>` import canonically. Binary and range call selection store
the published `BinaryOperatorCallTarget.declaring_type` rather than an AST owner
`TypeIndex`; codegen derives its ABI owner handle at that boundary.

Structural NTTP values are canonical through integral, bool, enum, named
bit-field, array, union-activity, float/double, null pointer-like, and
specialization member-pointer shapes. Class values carry ordered base/member
values with an explicit base count. Bit-fields normalize through declared type
and published width; array values preserve element type and outer bound; union
values key an explicit active variant or no-active state; float and double keep
typed exact values. Long double structural values are explicitly out of scope
until the compiler has real long-double support, so they stay fail-closed rather
than aliasing through double. Non-null pointer payloads remain fail-closed until
their carriers can represent them. Canonical imports and tracing use iterative
worklists and the documented 4,096-level guards.

Implicit copy/move construction and assignment are ODR-deferred. Semantic
analysis publishes selected special-member uses by owner `TypeId`, and codegen
drains that publication instead of inferring use from lowering paths. Template
bases without generated nodes receive unregistered copy/move nodes through the
same deferred queue. Constructibility has one shared authority,
`evaluateConstructibility`; zero-argument and argument-bearing paths agree on
canonical facts, with residual compatibility only where schemas are incomplete.

Selected full and partial class-template specializations share the primary
canonical identity where supported. Explicit full specializations publish the
primary `TemplateDeclId` and concrete `outer_template_args`; selected partial
nested classes preserve both their enclosing specialization and their own entity
identity. Named classes declared inside an explicit full specialization publish
their own entities under a declaration owner keyed by the concrete canonical
specialization. Class-template-owned member specializations compose the
enclosing class TypeId with the member template's own canonical arguments. The
enclosing owner is packed outside the member argument list, so owner and member
arguments remain separately observable. Nested member class templates recursively
compose each template-owned enclosing pattern, preserving the complete owner
chain. Selected member partial instantiations recover effective owner bindings
from the instantiated declaration and compose them with the actual member
arguments on their TypeInfo. Member partial patterns publish a canonical
environment before their base and body parse, so in-pattern member identities
anchor to the pattern instead of the primary or enclosing template. Data-member
copy then substitutes that pattern with the effective owner plus deduced local
bindings for both layout and the instantiated AST. Concept-constrained type
parameters and concrete non-type literal pattern arguments use the same
environment because constraints affect selection and concrete values already
carry canonical identity. Pack member partial patterns normalize each declared
parameter, including the pack, to one environment slot. Direct type-pack
data-member template-ids expand from the declared pack binding; outer binding
views retain every element, and member specializations split actual member
arguments from the instantiated owner. Supported materialized targets publish
matching syntax, field, and subobject TypeIds; class-template-owned targets
publish `memberTemplateSpecialization` with the instantiated owner TypeId
separate from the member arguments. Dependent qualified member-template fields
with direct type-pack expansions use the same resolved syntax for layout and the
copied AST; unresolved or still-dependent pack elements remain deferred. Scoped
owner bindings restore the prior registry entry after lookup. Direct member
function signatures, constructor parameters, and bodies use the same effective
owner plus local bindings as data members. Class-owned member specializations
already encode their owner in the member `TemplateDeclId`. Source-level nested
declarations under partial specializations are parsed and registered. The
importer remains fail-closed for missing, mismatched, unpublished, or unresolved
owner facts.

Canonical pattern environments are the intended partial-pattern identity for the
shapes 3A supports. The environment includes pack expansion markers, a stable
requires-clause identity, and a declaration identity for parameter concept
constraints, so pack, scalar, and constrained declarations with identical
normalized argument patterns get distinct environments. Top-level non-type,
pack, and concept-constrained pattern arguments now publish environments as well.
Pattern `StructTypeInfo` records are registered by that environment, and
partial-specialization instantiation prefers that record; the synthesized name
is only a fallback for patterns whose environment is not published. Synthesized
`$pattern` names currently carry a per-declaration ordinal so colliding patterns
do not share a type-table key; that is a temporary bridge, not semantic identity.
Remaining work is to extend environment coverage, key the remaining pattern
schemas by identity, and remove the name fallback. `TemplateDeclId`-keyed
registries and facade lookups remain boundary 6.

## Remaining 3A work

1. **Finish conversion declaration identity.** Publish declaration entities for
   member functions and constructors (boundary 6) so constructor templates can
   drop their within-snapshot compatibility key. Complete the derived-to-base
   and callable tails and remove compatibility selection where canonical import
   covers the source; keep it only for unrepresentable shapes and audit those
   boundaries before deleting them.
2. **Migrate remaining flat consumers (independent parallel track).** Move the
   remaining consumers onto published canonical facts and constructor/record
   schemas, leaving compatibility only where those schemas are incomplete.
   Residual fallback shapes are tracked in [KNOWN_ISSUES](KNOWN_ISSUES.md).
   Boundary 3A owns publishing trait operands in the shared evaluator; boundary 7
   owns consolidating comparison atoms. Do not route type-trait atoms back through
   the generic constexpr probe before those steps.
3. **Complete importer and declarator coverage.** `UnsupportedStaticMemberType`
   (1020) is the fail-closed guard for canonical families not yet imported.
   Class-template instance static members and data-member addresses still need
   declaration identity in constexpr payloads; instance entities need a key that
   distinguishes specialization arguments (boundary 6 registry work), so do not
   substitute spelling for it. Nested anonymous unions in ordinary structs and
   class-template instances share one storage cluster and retain distinct
   declared groups for canonical identity. Constant evaluation preserves the
   clauses assigned to a brace-elided aggregate member. Positional braces around
   nested anonymous unions are parsed before initializing the selected variant.
   The remaining empty-list case is tracked in
   [KNOWN_ISSUES](KNOWN_ISSUES.md#remaining-structural-nttp-shapes-need-canonical-value-import).
   Non-null pointer payloads stay fail-closed until their carriers can represent
   them.
   Long double structural values stay out of scope until the backend has real
   long-double support.
4. **Finish keying partial-pattern artifacts by canonical identity.** Callable
   declarators and alias targets now register their `StructTypeInfo` under the
   canonical pattern environment, and ordered member-pointer array patterns
   match by their declared spine rather than the flat element projection. The
   remaining name lookup in
   [known issues](KNOWN_ISSUES.md#partial-patterns-without-a-canonical-environment-still-resolve-their-record-by-spelling)
   covers only unnormalizable constraint identities and deferred dependent
   aliases; deleting it needs constraint normalization or boundary-8A replay.
   The per-declaration ordinal remains diagnostics-only and does not satisfy the
   parse-order or string-table-order criteria. `TemplateDeclId`-keyed registries
   and facade lookups belong to boundary 6; removing name-based partial replay
   and selection belongs to boundary 8A.
5. **Close and mutation-validate the 3A exit criteria.** Prove independence from
   parser/context stacks, parse order, and string-table insertion order; cover
   the remaining pointer-to-member, function, dependent, and template families;
   and remove the flat pointer-level and array-dimension fields from migrated
   semantic paths. Array-member initialization now reads canonical extents.
   Direct pointer-to-member-pointer declarators retain ptr-operator order, owner
   identity, and per-level cv for canonical import. Plain member-pointer aliases
   still materialize through the flat projection, including the member-pointer cv.
   Remaining flat consumers include constexpr value-model peels and
   template-argument projections. Remaining identity coverage is tracked in
   [known issues](KNOWN_ISSUES.md).

Before declaring 3A complete, check every exit criterion in the plan and read its
[parallel architecture experiment](2026-08-24-parallel-front-end-architecture-experiment.md).
Boundary 3B (ABI-conforming mangling) and boundary 4 (authoritative expression
sema) follow 3A. Do not route around unfinished canonical-type ownership to start
them.

### Bounded unsupported cases

These seed adjacent slices; the authoritative inventory is
[known issues](KNOWN_ISSUES.md).

- Constraints: ordinary constrained member-template calls now evaluate
  associated constraints, exclude unsatisfied candidates, and diagnose
  incomparable satisfied constraints. Complex non-type concept argument
  expressions, constraints over packs or arrays, member/function dependent
  decorations, and forms that cannot be normalized still leave candidates
  unordered. Constrained free-function templates,
  packs, and non-type template parameters are unsupported in address deduction;
  complex NTTP expressions, non-literal dependent arguments, non-type packs, and
  a C-style ellipsis combined with a pack are unsupported.
- Evaluated function-template address arguments still need IR materialization of
  the selected specialization.
- Materialized non-virtual member-function pointers lower to indirect calls
  using the canonical owner for receiver adjustment. See the remaining
  [address and conversion gaps](KNOWN_ISSUES.md#member-function-pointer-address-of-only-lowers-non-virtual-non-adjusted-cases).
- Conditional array decay and builtin subscript element extraction are
  structural-only. An implicit class-template specialization's `*this` uses that
  specialization. A pointer to a nested class of that specialization is a
  nested record under the specialization. A dependent class-template pattern,
  or an instantiation whose owner cannot be imported, still pops one flat
  pointer level, and an array object without a published id fails closed.
- The canonical record constructor schema is published independently of the field
  schema. A constructor whose parameter types do not import structurally is
  skipped; consumers fall back only when no constructor is importable. The field
  schema is still unpublished for anonymous-union and unimportable-member records
  and is not published for class-template specializations, which do publish the
  constructor schema.
- Nested classes of selected partial specializations now publish direct members,
  aliases, replayed dependent deferred bases, default member initializers, and
  base default construction. Other advanced nested-body effects still need the
  full instantiated-owner path.
- Built-in operator classification for arithmetic, bitwise, shift, comparison,
  and logical operators is shared through `TokenKind.h`. Built-in `&&` and `||`
  lower through short-circuit IR blocks, so the right operand is evaluated only
  when the left operand does not determine the result.
- Same-spelled class and member templates under distinct owners now keep
  distinct instantiation cache keys and generated names through their qualified
  owner spellings rather than numeric `TemplateDeclId` suffixes. Explicit calls
  to different member-template overloads also keep separate declaration-keyed
  instantiations, and replay of an enclosing template body preserves the
  concrete owner identity and the substituted call-argument types. Inline
  class-template-owned `operator[]` member templates now participate in subscript
  call binding: semantic analysis finds the operator template separately from
  concrete overloads, deduces its arguments from the index, and instantiates the
  selected body through the path already used by `operator()`. Inline
  class-template-owned binary operator templates use the same shared mechanism:
  semantic analysis detects operator templates in the visible class hierarchy,
  deduces from the right operand, instantiates through the member-template path,
  and binds the selected body through the member call target. A non-const
  template cannot bind through a const receiver and reports #1710; multiple
  visible template owners report #1305 instead of binding one body.
- Member alias target materialization now keeps grouped pack bindings, so
  adjacent expansions such as `Pack<A..., B...>` preserve argument boundaries
  for empty, trailing-empty, and multi-element packs.
- Unary `+`, `-`, and `~` now publish the promoted `int` result type through
  parser expression typing and constant evaluation, so `auto`, `decltype`, and
  call deduction observe the same integral promotion as semantic analysis.
- Class-template-owned direct, nested, and selected partial member
  specializations compose the full owner chain and keep member arguments
  separate. Concept-constrained type, concrete non-type literal, and pack member
  partials publish canonical parameter environments, and direct member function
  signatures, constructors, and bodies substitute effective owner bindings.
  Direct type-pack data-member template-ids publish concrete argument lists for
  namespace/non-template-class targets. Callable member declarations normalize
  legacy return-type/pointer function-pointer arguments to canonical callable
  identity for partial-specialization deduction. Callable-pack,
  non-type-parameter/alias/trailing-requires member partials and other dependent
  owner/member arguments remain deferred. Nested classes inside selected member
  partials retain and publish their method bodies through source aliases for
  both global and namespace-qualified owners. Declaration namespace resolution is
  centralized for class-owned template names.
- Non-null object pointer target identity, ambiguous/virtual-base member
  pointers, unpublished dependent bases, and the nested
  anonymous-union-in-anonymous-union hierarchy still need canonical subobject
  identity.

## Other open boundaries

- **Scratch rollback and publication:** `FrontendScratchTransaction` journals
  scratch state, candidate diagnostic records and note attachments in both the
  frontend and bound Parser engines, `DeclarationBuilder`, `TemplateDeclTable`,
  legacy type-registry rows and name/native bindings, index-keyed cold type
  payload stores, pointer-keyed legacy `StructTypeInfo`/`EnumTypeInfo` arenas,
  bound `SymbolTable` publication maps, pre-existing `TypeInfo` row snapshots,
  array type normalization, namespace metadata, parser cursors and context
  stacks, pack/lambda-capture stacks, pending explicit template arguments,
  function/linkage and calling-convention state, AST owner rewrites, and whole
  declaration snapshots. Scope creation, cursor movement, and `ScopeRecord`
  publication roll back together after symbol-map undo; nested commits stay
  provisional until the outer transaction commits. In-place
  `StructTypeInfo::member_functions` attachments and vtable state are
  snapshot-journaled so rollback restores surviving element addresses and vtable
  pointers without leaving popped virtual members referenced. The `decltype`
  default-argument reparse and template-substitution speculative constant-expression
  probes, including the pending-root normalization those probes trigger,
  constructor-template candidate and member-template shape probes, member-template
  deduced/explicit candidate deduction, default-template-argument reparses, CTAD
  deduction-guide/constructor attempts, semantic member operator selection,
  failed lazy member signature probes, and explicit drains in function-call
  substitution are integrated with frontend scratch transactions. Conversion-function
  signature probes run every candidate in a rolled-back scratch transaction and commit only
  the selected signature or body; member-template and CTAD candidate probes replay
  only the selected candidate's materialization, while hard-use `typename` and
  non-type defaults whose reparse materialized a root are replayed outside the
  rolled-back probe at the outermost transaction boundary. Replay requests are
  scoped to the recording transaction segment, sanitize their saved parameter and
  argument AST references, refresh later defaults in the chain from replayed
  prefix arguments, fail closed with `InternalError`, and defer replay out of
  destructor rollback until a controlled drain.
  Committed
  `tryMaterializeLazyCallTarget`/`tryMaterializeLazyReceiverMemberTarget`
  materialization is covered when reached under an enclosing scratch transaction:
  rollback restores the lazy-member registry, ODR-use marks, cached signatures,
  the template-registry instantiation cache and outer-binding map, parsed bodies,
  pending roots, member attachments, vtable state, semantic results, and
  diagnostics. Deferred front root insertions and token-save removal, semantic
  codegen-ready class entities, `StructTypeInfo` participation/readiness
  snapshots, ODR-use special-member records and keys, cast-info entries,
  pointer-keyed query caches written by the transaction (including keys whose AST
  node survives, so stale entries are invalidated), and pending
  receiver-call/copy-init annotations are journaled or swept with the
  transaction; validity sweeps for pending receiver calls check both the call and
  its owning function. Token saves store the open checkpoint's identity so
  nested checkpoint restores do not pop parent deferred roots.
  Canonical-shape probes,
  substitution/partial-specialization and
  overload-resolution/SFINAE probes outside the constexpr path, and EH/throw-catch
  paths remain outside. The
  process-global `gLazyMemberResolver` cache; the remaining `gTemplateRegistry`
  maps (`templates_`, `template_parameters_`, `specializations_`,
  `specialization_patterns_`, `class_template_specialization_patterns_`,
  `failed_instantiations_`, `out_of_line_variables_`, `out_of_line_members_`,
  `out_of_line_nested_classes_`, `alias_templates_`, `variable_templates_`,
  `variable_template_specializations_`, `deduction_guides_`,
  `instantiation_to_pattern_`, and pattern metadata); and the
  lazy-class/static-member/type-alias registries are not journaled. Rolled-back
  template-registry instantiations use retained tombstones rather than erasure
  to keep the flat-template-storage inventory unchanged, and both journaled
  registries reject `clear()` while a transaction is open. The namespace and
  type-registry journals remain
  process-global: overlapping frontend transactions from different contexts are
  rejected, but ordinary writes from another context are not isolated. See
  [known issues](KNOWN_ISSUES.md).
- **Compiler bugs and bounded unsupported cases:** consult
  [known issues](KNOWN_ISSUES.md) before selecting adjacent work; add newly found
  bugs there.
- **Boundary 4/9 fact handoffs:** new-expression allocation, per-leaf
  initialization, and NRVO eligibility are published by sema and consumed by
  lowering; the return site gates the hidden slot on published exit `ExprId`s,
  and NRVO candidate keys remain source positions until Boundary 5 publishes
  declaration identity for block-scope locals. Lambda closure identity and the
  captureless conversion to function pointer are published as sema facts and
  consumed by lowering; generic lambdas and their target-dependent conversion
  remain Boundaries 6 and 8A. Rewritten comparisons follow the same rule: sema
  selects the concrete `<=>` candidate (including reversed synthesized operand
  order), publishes the `<=>` call and the comparison-category call against
  literal `0` on the binary expression's `ExprId`, and lowering emits that pair
  instead of scanning `StructTypeInfo`. The parser-synthesized six comparison
  members and their dedicated `<=>`-lookup lowering are deleted; a defaulted
  `<=>` body and a defaulted `==` memberwise body keep their own generation.
  Member `<=>` templates and other template-owned candidates stay fail-closed
  until Boundary 5's shared overload engine ranks them. See the
  [lowering plan](2026-08-24-front-end-rearchitecture-plan.md#architecture-boundary-9-semantic-ast-to-ir-lowering).
- **Raw-pointer-keyed semantic tables:** no migration-era table remains; the
  `const void*` inventory ratchets legacy sema, parser, and codegen sites and
  rejects new ones. Same-type initializer constructor selection is published on
  the initializer expression as the sole authority for published initializer
  expressions; lowering, traits, catch parameters, and late IR consume that fact
  when a published initializer expression exists and otherwise use the sema-owned
  class-level view over the same candidate set. Template pattern access checks use
  a journaled bit on the declaration because those bodies publish no canonical identity.
- **Boundary 4 follow-up - constructor selection:** for published initializer
  expressions, sema now ranks same-type initializers by real reference binding:
  non-explicit own-type reference constructors, retained deleted declarations,
  and materialized constructor templates. It publishes one `ExprId`-keyed fact
  (winner, reference-specific conversion sequence, winner flags, source
  location), and deleted/access diagnoses follow the selected declaration on
  that path. Inherited/base constructors are not ranked (copy/move constructors
  are not inherited per [class.inhctor]/1), explicit constructors are excluded
  ([over.match.ctor]), and all remaining consumers read the published
  `ExprId`-keyed fact or the sema-owned class-level view over the same candidate
  set; `findPreferredSameTypeConstructor` has been retired. The fact is the sole
  authority for published initializer expressions. `--dump-sema-facts` prints the
  winner fact plus candidate ranks recomputed from the current AST for the
  limited set of own-type reference constructors in `member_functions` and
  `deleted_constructors`; the ranks are not stored in the fact, and inherited
  or base candidates and template provenance are not shown. Canonical record
  constructor schemas now publish deleted copy/move/default declarations from
  their real signatures, carrying reference kind, cv, and the canonical referent
  as parameter TypeIds; the class-level deleted-special-member mask still governs
  implicit constructor synthesis but no longer gates same-type selection or
  deletion diagnosis. `classifyDeletedSpecialConstructor` now sets that mask by
  comparing the parameter's published canonical referent TypeId with the owner's
  canonical TypeId, so alias and qualified spellings no longer leave it unset;
  owners without a published canonical identity fail closed. Canonical
  constructibility falls back to the structural class importer for a
  specialization argument only to establish an authoritative deleted best match:
  a deleted one-parameter non-template constructor whose canonical parameter
  TypeId equals the argument on the schema's own owner type, with no equal
  non-deleted parameter shape, or a deleted cv-compatible own-type reference
  constructor whose parameter cv is no more qualified than the argument cv and
  which binds the argument directly (an rvalue binds to an lvalue reference only
  when const non-volatile, covering `D&`, `const D&`, `volatile D&`,
  `const volatile D&`, `D&&`, `const D&&`, `volatile D&&`, `const volatile D&&`),
  provided no non-deleted constructor binds at least as well under [over.ics.rank]
  and no constructor template deduces a strictly better reference binding.
  Constructor-template parameter shapes are checked structurally through
  transaction-local canonical substitution from the authoritative owner's AST;
  any shape that cannot be proven decisive defers to the compatibility resolver
  because pattern-keyed schemas are not authoritative there. That is a sufficient
  deleted-wins condition under [over.match.best]/2.4 before Conditional entries
  defer. When canonical selection defers on a Conditional constructor-template
  entry, the compatibility constructibility resolver deduces the template
  parameter through transaction-local canonical substitution and rejects a
  substituted reference binding that violates [dcl.init.ref]/5.2 (an rvalue
  cannot bind an lvalue reference to a volatile-qualified type); the same
  canonical direct-binding rule also vetoes implicit copy/move bindings whose
  cv-qualification the compatibility planner would otherwise accept, including
  concrete constructor-template specializations on direct constructor calls.
  For a by-value deduced constructor-template parameter, [temp.deduct.call]/2
  strips top-level cv and the canonical copy-binding check requires a usable
  copy/move constructor of the deduced class type, so volatile arguments cannot
  copy into `U` whose own `const T&` copy constructor cannot bind volatile.
  The by-value copy walk uses a parent-linked active-class frame capped at 64
  levels to bound native stack recursion. Past the cap the guard is fail-closed:
  it returns `nullopt` with no viability decision, so valid very deep chains of
  by-value constructor-template classes are not recovered by the compatibility
  resolver and can be rejected with `NoMatchingConstructor#1508` where clang++
  accepts them, rather than being decided by further canonical analysis.
  General constructor-template ranking still depends on Boundary 6
  declaration identity. Sema suppresses an implicit twin
  only when a deleted declaration has the same referent shape, and
  constructor-call, initializer-list,
  and codegen selections consume the selected declaration's published facts with
  the initializer's real cv-qualification. Throw operands publish their source
  cv on the same `ExprId`-keyed semantic result, and throw codegen consumes that
  published cv both when it requests deferred same-type constructor bodies and
  in the late-IR copy/move selection, so it chooses the declaration sema
  diagnosed instead of a cv-less class-level winner. Where no throw result is
  published, lowering passes `CVQualifier::None` explicitly to the sema-owned
  class-level view. See the
  [rearchitecture plan](2026-08-24-front-end-rearchitecture-plan.md#same-type-constructor-selection-within-boundary-4).
  Remaining behavior gaps are in
  [known issues](KNOWN_ISSUES.md#assignmentinit-still-has-unresolved-ownership-paths).
- **Template-instantiation stack safety:** class-base preflight schedules plain
  nested-class member-type chains ending in a class-template-specialization alias
  (`tests/test_deep_nested_member_type_base_chain_ret0.cpp`); member-template
  segments and indirect alias targets remain open, and boundary 8A's AST-based
  instantiation and old-path deletion criteria are unfinished.
- **Modular build and stack instrumentation:** the modular target is warning-clean
  again under `-std=c++20 -Wall -Wextra -Wshadow -Werror -Wno-missing-braces`.
  Missing direct includes were added where headers had been consumed transitively,
  unity-only helpers are now shared inline helpers, and `-fstack-usage` can be
  collected from the modular build. The changed recursive-path frames are constant
  size and stay bounded with logical template depth.
- **Callable ABI mangling:** See [Boundary 3B coverage](#boundary-3b-implemented-coverage)
  and [remaining ABI work](KNOWN_ISSUES.md#remaining-boundary-3b-mangling-paths).
- **Pointer RTTI:** `typeid` carries the canonical pointer or member-pointer
  `TypeId` to the ELF and COFF writers; COFF descriptors coalesce across
  translation units. Class, nested-class and class-template operands now publish
  canonical `TypeId`s. ELF `_ZTS`/`_ZTI`, base references and catch type tables
  use the Itanium encoder. COFF class catch entries and thrown public-base
  records use the same canonical MSVC descriptors as class RTTI. Remaining
  [reference binding](KNOWN_ISSUES.md#typeid-results-cannot-be-bound-to-a-type_info-reference)
  and [type publication](KNOWN_ISSUES.md#some-member-pointer-spellings-lose-type-identity-before-rtti-emission)
  gaps are in known issues; see the [RTTI plan](RTTI_IMPLEMENTATION_PLAN.md).
- **Boundary 4 handoff - member-function-pointer descriptor identity:** dependent
  address NTTP cases still return `Unresolved`, and the identity stamp should
  move into the remaining signature writers so the centralized step can be
  dropped.
- **Runtime member-function-pointer lowering:** an address-of now materializes
  the callee's code address for a non-virtual member that needs no `this`
  adjustment, and a tagged reference to a read-only
  `{target, adjustment, flags}` descriptor when `[conv.mem]` converts the owner
  from a non-primary base or the member is virtual. Calls branch on the tag,
  apply the descriptor's published canonical base offset, and dispatch through
  the declaring class's primary vtable slot for virtual members. The remaining
  value-conversion and secondary-vtable gaps are recorded in
  [known issues](KNOWN_ISSUES.md).
- **Partial-specialization identity handoff:** canonical pattern identity and
  pattern-schema keying are 3A work; `TemplateDeclId`-keyed registries,
  specialization and instantiation caches, and facade lookups are boundary 6;
  removing name-based partial-specialization replay and selection is boundary 8A.
  Synthesized `$pattern` names are diagnostics only in all three.
- **Out-of-line member function template identity:** a definition with a resolved
  class-template pattern owner or a published plain-class `EntityId` adopts the
  in-class `TemplateDeclId` when the member name, template parameter shape,
  signature, and constraints match. A template-head and a trailing
  `requires`-clause are merged into one associated-constraint formula, so a
  two-head overload carrying both clauses selects its declaration by the full
  conjunction, and three-head definitions with a member-class head clause,
  merged function clauses, or an operator declarator adopt identity. Constraint
  formulas also cover named concepts with simple requires-expression bodies.
  Pack-expanded primary heads and renamed two-head definitions still match by
  declaring head and position. Partial-specialization heads and unmigratable
  constraint formulas remain fail closed; see the
  [unresolved shapes](KNOWN_ISSUES.md#out-of-line-member-function-template-identity-has-unresolved-shapes).
- **Negative tests:** encode the exact expected diagnostic ID multiset in the
  filename (`_e1001.cpp`, `_e1003_e1051.cpp`); `_fail.cpp` is reserved for the
  immutable legacy inventory.

## Active findings

- The [top-level declaration retry](../src/Parser_Decl_FunctionOrVar.cpp) can
  mask a function-parse failure that carries no `DiagnosticId`.

## Validation handoff

After compiler-source changes, build with `.\build_flashcpp.bat`; run focused
regressions while iterating, then `pwsh tests/run_all_tests.ps1` when ready.
Never run the full suite concurrently with the build. On Linux, the equivalent
native build is `make test -j4 CXXFLAGS='-std=c++20 -Wall -Wextra -Wshadow
-Werror -Wno-missing-braces'`.

After canonical identity changes, run
`python tests/architecture/run_canonical_types.py --mutations`; update changed
anchors while preserving each mutation's required rejection. Retain the native
end-to-end pointer-to-reference diagnostic guard: parenthesized, chained, and
nested reference aliases must report #1001 at the pointer token; valid
function-returning-reference declarators must still parse.

Run the host-native migration-counter and identity-inventory scripts under
`tests/migration_counters/` after compiler changes and keep every fixed-corpus
entry within baseline. A full `run_all_tests.ps1` run also executes the
flat-projection reader inventory (`tests/architecture/run_flat_projection_reader.py`);
focused runs skip it. The gate counts alias accessors as well as direct field
reads. Baselines are shared by the Windows and Linux jobs and the ratchet only
rejects values above the baseline, so an entry whose count differs per platform
records the higher measured value. A new counter has four registration surfaces:
the print in `MigrationStats.h`, the PowerShell mapping in
`tests/runner/RunnerCommon.ps1`, the bash mapping in `tests/runner/runner_common.sh`,
and the sample telemetry strings in both runner self-test scripts.

Keep the 1,024-level constexpr aggregate case as the validation target; the open
[qualified object](KNOWN_ISSUES.md#constexpr-member-access-requires-an-unqualified-object-spelling)
and [reference argument](KNOWN_ISSUES.md#constexpr-aggregate-reference-parameters-lose-namespace-scope-arguments)
cases are tracked in known issues. For recursive-path changes, report the largest
changed native stack frame and whether stack use stays bounded as logical depth
grows; do not raise the stack limit to make a regression pass. Canonical traversal
is iterative where noted, but surrounding parser/substitution/lowering paths
still recurse and do not establish bounded native stack use for the whole
template pipeline. Retain the 1 MiB native callable and canonical worklist
guards, the 128-level alias limit, and the 4,096-level import/trace guards.
Current measured sizes to preserve: `StructMember` is 320 bytes and
`TypeSpecifierNode` is 600 bytes on the measured Windows x64 build.

The inline dollar-recovery inventory and canonical-adapter source corpus remain
within their supported/deferred baselines. Gate 0's Windows and ELF
multi-translation-unit checks remain required compatibility evidence. See the
plan for complete boundary-specific validation.
