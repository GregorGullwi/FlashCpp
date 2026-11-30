# Front-end migration progress

This is the handoff for agents continuing the migration. The
[rearchitecture plan](2026-08-24-front-end-rearchitecture-plan.md) is
authoritative for the design, boundaries, and exit criteria. This file records
the current boundary state and validation contract; completed implementation
history belongs in git and the regression suite. Unresolved gaps are documented
only in [KNOWN_ISSUES](KNOWN_ISSUES.md); link there instead of restating them.

## Next 3A action

**Make `TypeId` the conversion currency** (Remaining 3A work item 1). The
conversion-template discovery is complete; the remaining conversion identity
gaps are tracked in
[known issues](KNOWN_ISSUES.md#user-defined-conversion-identity-gaps).
The remaining callable-pattern gaps in that inventory and the flat-consumer
migration in item 2 stay independent. The
provisional-publication slice is complete: nested callable signatures are
candidate-owned and whole-signature canonical publication rolls back as one
transaction. Type-pack materialization stays deferred to boundary 8A until 3A
closes.

The consolidated lvalue-marker guard in the projectable conversion planner is a
temporary 3A bridge. Value category still rides on `TypeSpecifierNode` for
ordinary lvalue expressions; boundary 4 moves it to the semantic expression
result and deletes that guard rather than extending it with another conversion
tail. See boundary 4 in the
[rearchitecture plan](2026-08-24-front-end-rearchitecture-plan.md).

## Const-object member qualification boundary

Assignment constness reads the published canonical structural type when one
exists, so an object's const qualification reaches the outermost ordered wrapper
of a non-projectable member such as `int* (*)[3]`. The flat compatibility
projection remains the fallback only for types without a structural identity.
Parser member-access typing adds only the receiver's cv to an ordered wrapper;
the spine already carries the member's declared qualifiers, so a base const in a
shape like `const int* (*)[3]` cannot move to the wrapper.

## Provisional-publication slice

**Separate provisional type publication from required instantiations.**
Value-pack substitution now stages its expressions until every element finishes,
then interns their identities atomically. Expansion appends to the caller's
result buffer and stages AST/ID pairs in one scratch allocation; batch interning
uses no temporary vectors. A later element's hard error publishes
no prefix of candidate expression IDs. Failed batch publication restores hash
buckets and live IDs, retains stable committed IDs, and reuses arena slots.
Required earlier class instantiations stay available and errors in separately
instantiated bodies still propagate, as required by C++20 [temp.deduct]. Native
checks cover the previous one-ID leak, successful publication, duplicate IDs,
late hashing failure, and rollback across an arena-chunk boundary.

Dependent-name canonical restamping now runs after semantic type substitution
and member-pointer owner rebinding succeed. Only a surviving stamp enters a
canonical-type transaction, which publishes after the replacement is applied.
Unsupported later bindings and failed restamps discard their imported type
prefix; required dependency instantiations stay outside that transaction.
Native guards cover late unsupported bindings, a class-body hard error, and a
1,024-segment qualifier path with stable repeated substitution identities.

Pure callable-component imports and structural substitution publish through a
local canonical transaction. Callable environment imports also publish only
after every argument imports successfully; an unsupported later argument leaves
no bulk-import prefix. Signature substitution now copies every reachable nested
callable signature into the persistent function-signature arena before walking
it, and the whole signature walk runs inside one canonical transaction. Nested
callable links are stable arena pointers instead of per-node `shared_ptr`
ownership. A later component failure rolls back earlier component publications
without rewriting caller-owned nested signatures, while a successful candidate
still publishes when the walk completes. Native checks cover unsupported
imports, an existing structural rejection, whole-signature rollback after a
later failure, nested-candidate ownership, and successful retry with committed
identities.
Callable-component argument lists use one scoped scratch buffer of canonical
arguments, passed directly as a span. This avoids a temporary type-ID vector and
the type-ID overload's conversion buffer; success and failure restore the outer
scratch mark. A 32-argument regression checks repeated reuse and stable published
identities after the argument storage has been reclaimed.

Canonical owner publication now includes the enclosing owner import when stamping
a materialized member class-template type. Member-function-pointer owner probes
also discard incomplete argument imports and unchanged-owner work. A distinct
owner identity commits only when it is attached to the output type; required
owner materialization starts after the probe transaction has ended. Native guards
cover late failure, successful owner publication, and retained callback effects.

The legacy type registry now has a candidate-local publication journal. A frontend
publication transaction snapshots newly publishable top-level `TypeInfo` rows,
name bindings, and native-type bindings; commit promotes the snapshot, while
rollback restores overwritten bindings, removes new ones, and truncates the row
count. Nested commits remain provisional until the outer transaction commits.
Overlapping publication transactions from different live frontend contexts are
rejected before opening global journals; same-context nesting remains supported.
Admission now unwinds every successfully opened parser, namespace, legacy-type,
and table journal if a later acquisition fails, preserving any enclosing probe.
Legacy journal frames stay stable during growth; rollback swaps saved maps back
without constructing or moving a frame during exception cleanup.
Completion first validates participating journal ownership, nesting, and parser
rollback roots before closing or rewinding any component. Nested declaration
commits prepare parent undo capacity first, then transfer owned parameter keys
with no-throw moves so their payloads cannot allocate after canonical commit.
Scope creation and cursor movement now share that boundary: symbol-map undo runs
before provisional symbol-table slots and frontend `ScopeRecord`s are truncated.
Rollback restores the current, lookup, and declaring cursors; nested commits stay
provisional, and persistent-scope reset is rejected during an open transaction.
Bound symbol tables roll back their own unfinished journals before unregistering
on destruction, preserving undo of retained declaration changes. Context teardown
detaches surviving tables. Tables are pinned, and parser/test
resets use an explicit reset that rejects active table journals, detaches before
clearing local state, and preserves the context's retained scope records.
Scope entry preflights the proposed local scope ID and parent through the same
context validation used at publication. A conflicting table is rejected before
local scope/cursor changes or namespace creation/declaration; independent table
topologies remain unsupported.
Frontend scratch transactions also journal their context-owned diagnostic
records, severity counts, and note attachments to retained diagnostics. Nested
commits stay provisional, while template-context guards own their independent
stack. Structured `CompileError` values now own their text, referenced notes,
and instantiation context independently of the engine, including across copies,
moves, rollback, and engine destruction. Engine backing storage remains live for
borrowed diagnostic views; the separate parser `CompileContext` engine is not
automatically enlisted.
Scratch rollback now covers legacy type-registry rows and cold payloads, legacy
AST storage, Parser publication checkpoints, bound parser diagnostics, and
in-place rewrites for declaration, type-specifier, and mutable expression and
statement owners. The authoritative coverage and remaining speculative-parsing
gaps are maintained only in
[KNOWN_ISSUES](KNOWN_ISSUES.md#production-speculative-parsing-is-not-yet-integrated-with-frontend-scratch-transactions).
The type-pack materialization transaction and required-dependency isolation are
Boundary 8A work and remain deferred until Boundary 3A closes. Boundary 3A and 8A
remain incomplete.

Direct type-pack data members now retain empty/full packs, written CV/pointer
wrappers, enclosing-owner identity, and canonical subobject schemas. Coverage is
in `test_canonical_member_partial_type_pack_fields_ret0.cpp` and native
identity/boundary guards; removing declaration binding or expansion is rejected.
Single nontrivial patterns such as `Wrapper<Tail>...` now substitute the generic
type expression per pack element, including nested and pointer-wrapped wrappers,
while preserving the instantiated owner and canonical field type.
`test_canonical_member_nontrivial_type_pack_fields_ret0.cpp` covers empty/full
packs, owner-sensitive layout, and wrapper nesting; the native `Nontrivial member
pack fields retain wrapped elements and owners` test checks canonical owner and
member argument identity and rejects flattening the wrapper per element.
Lockstep expansion collects every bound pack referenced by the element pattern,
requires equal lengths and concrete elements, and substitutes one element from
each pack per result. The native `Lockstep member pack expansion substitutes
every referenced pack` test supplies two packs explicitly, verifies both
resulting `Pair` arguments, and checks the canonical owner and member-argument
identities. A same-spelling dependent name that is only available as a scalar
keeps the field dependent instead of materializing a wrong concrete type. The source regression
`test_enclosing_owner_pack_lockstep_member_field_ret0.cpp` and native canonical
checks cover empty, single-element, and mixed-type enclosing/member packs,
owner-sensitive layout, and ordered wrapper identities. `OuterTemplateBinding`
retains the existing binding representation in an out-of-line vector (24 bytes
of added record storage); its flattened fields are derived compatibility views.
Argument-list storage sharing also preserves exact legacy type-index projections
when semantic builtin identity considers indexed and unindexed arguments equal.
The adapter and spelling-based lookup remain scheduled for deletion at 8A.
Mixed scalar/pack element patterns now expand in lockstep as well: the scalar
argument is reused for every pack element while every pack is still required to
be bound and concrete. `test_lockstep_mixed_scalar_pack_member_field_ret0.cpp`
covers empty packs, owner-sensitive layout, and reuse of the scalar element, and
the native `Mixed scalar and pack member fields preserve canonical owners` test
checks the canonical owner and ordered `Pair` arguments. Single-pack
namespace-scope targets such as `List<Wrap<Tail>...>` now share the lockstep
helper; `test_namespace_scope_lockstep_pack_member_field_ret0.cpp` covers empty
and full packs, and the native `Namespace-scope lockstep targets preserve
canonical arguments` test checks the ordered wrapper arguments. Multi-pack
namespace-scope targets now consume the grouped effective environment:
`test_namespace_scope_lockstep_multipack_member_field_ret0.cpp` covers empty,
single-element, and full enclosing/member packs, and the native
`Namespace-scope multipack targets preserve canonical lockstep arguments` test
checks the ordered `Pair` arguments. Unequal referenced pack lengths now produce
`TemplatePackLengthMismatch` (#1820) for member and namespace member-field
expansions; `test_member_pack_length_mismatch_e1820.cpp` pins the diagnostic.

`TemplatePackExpansion.h` now shares iterative type/expression scanning,
current-versus-inner expansion classification, concrete/equal-length validation,
element iteration, and scalar binding overlays. Nested argument-list storage
preserves written expansion markers independently of semantic argument identity.
Inner expansions retain their complete binding even when the same pack also
appears in the outer expansion. Nested field, repeated-pack, deferred-base, and
NTTP-field regressions cover unequal inner/outer lengths, empty packs, mixed
sizes, and inner compile-time folds. Native checks pin nested canonical arguments,
syntax/schema agreement, storage metadata, and a 1,024-level iterative scan.
Runtime function-parameter fold replay and alias/variable-template flattened
adapters remain legacy paths scheduled for boundary 8A.

## Current state

Boundary **3A (canonical types)** is active and incomplete. The explicit-criteria
rollup is **10/79 complete**; the only completed 3A exit criterion is that
pointer-to-member overloads distinguish owner and pointee types. Passing tests or
the breadth of landed code do not complete the boundary.

### Explicit exit criteria

The rollup counts these completed criteria:

- Boundary 0 (3):
  - outside-engine diagnostics have a baseline and a boundary-11 removal target;
  - structured diagnostics are test-assertable;
  - fixed-corpus counters and static inventories are visible in CI.
- Boundary 1 (6):
  - IDs cannot be constructed from pointers;
  - discarded scratch bytes are bounded and measured;
  - leaving scope preserves lookup information;
  - initial declaration-merge regressions pass;
  - the legacy allocation guard rejects non-legacy semantic nodes;
  - no new semantic object enters `ChunkedAnyVector`.
- Boundary 3A (1): pointer-to-member overloads distinguish owner and pointee types.

Boundary 3A defines six criteria in the
[plan](2026-08-24-front-end-rearchitecture-plan.md#architecture-boundary-3a-canonical-types);
the other five remain open: canonicalization must not inspect parser or
member-context stacks, parse order and string-table insertion order must not
alter type identity, interleaved pointer/array/function/member-pointer
declarators must have one structural representation, and flat pointer-level and
array-dimension fields must be absent from migrated semantic paths.
Mutation-validated evidence covers the two order-independence criteria for the
canonical node families landed so far, but does not complete them.

Canonical inheritance is published as `TypeId` class-base schemas, including the
finalized ABI virtual-base table. Publication is transactional and rejects
conflicting order, duplicate targets, and self edges. AstToIr derived-to-base
address/pointer adjustments, explicit `static_cast` lowering, and IRConverter
validation consume `tryFindPublishedVirtualBaseIndex` and fail closed when a
virtual conversion has no published entry. `DerivedBaseConversionInfo` carries
only the relation kind; runtime and constructor offsets use
`tryFindPublishedDerivedBaseOffset`, which now requires the canonical class
graph and fails closed when either endpoint cannot be imported. Non-null object
and function pointer specialization arguments carry their published target
EntityId and function signature, and non-null member pointers carry their
canonical member value, so bases such as `Base<&global>`, `Base<&function>`, and
`Base<&Class::member>` import canonically. Binary and range call selection store the published
`BinaryOperatorCallTarget.declaring_type` rather than an AST owner `TypeIndex`;
codegen derives its ABI owner handle at that boundary.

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
specialization. `test_full_specialization_nested_conversion_ret0.cpp` checks
qualified lookup, overload selection, and reference conversion for two full
specializations with same-named nested classes. Class-template-owned member
specializations compose the enclosing class TypeId with the member template's
own canonical arguments. The enclosing owner is packed outside the member
argument list, so owner and member arguments
remain separately observable. Nested member class templates recursively compose
each template-owned enclosing pattern, preserving the complete owner chain.
Selected member partial instantiations recover effective owner bindings from the
instantiated declaration and compose them with the actual member arguments on
their TypeInfo. Member partial patterns publish a canonical environment before
their base and body parse, so in-pattern member identities anchor to the pattern
instead of the primary or enclosing template. Data-member copy then substitutes
that pattern with the effective owner plus deduced local bindings for both layout
and the instantiated AST. Concept-constrained type parameters and concrete
non-type literal pattern arguments use the same environment because constraints
affect selection and concrete values already carry canonical identity. Pack
member partial patterns normalize each declared parameter, including the pack,
to one environment slot. Direct type-pack data-member template-ids expand from
the declared pack binding; outer binding views retain every element, and member
specializations split actual member arguments from the instantiated owner.
Supported materialized targets publish matching syntax, field, and subobject
TypeIds; class-template-owned targets publish `memberTemplateSpecialization` with
the instantiated owner TypeId separate from the member arguments. Dependent
qualified member-template fields with direct type-pack expansions use the same
resolved syntax for layout and the copied AST; unresolved or still-dependent
pack elements remain deferred. Scoped owner bindings restore the prior registry
entry after lookup. `buildAccumulatedOuterTemplateBindingInto` populates empty
caller-owned storage so this bridge does not place the large binding return
object in a recursive lookup frame. `tests/test_canonical_member_pack_instantiated_owner_ret0.cpp`
checks empty/full packs, owner-sensitive layout, and written pointer qualifiers;
the native identity guard checks syntax and record schema against the same
owner-bearing TypeId and rejects removal of the owner handoff.
`tests/test_canonical_member_template_owned_fields_ret0.cpp`
covers the runtime owner-sensitive field, and the native
`Member template specialization syntax retains its instantiated owner` test
covers same-arguments/different-owner identity plus the missing-owner mutation.
Nontrivial single-pack expansions recover the referenced pack from the element
pattern's type arguments and substitute the generic expression once per concrete
element instead of rebinding the bare pack element; still-dependent patterns
remain deferred. `test_canonical_member_nontrivial_type_pack_fields_ret0.cpp`
covers wrapped, nested, and pointer-wrapped element patterns plus owner-sensitive
layout, and the native `Nontrivial member pack fields retain wrapped elements and
owners` test pins the canonical owner and member argument list.
Direct member function signatures, constructor parameters, and bodies use the same
effective owner plus local bindings as data members.
Class-owned member specializations already encode their owner in the member
`TemplateDeclId`. Source-level nested declarations under partial specializations
are parsed and registered. The importer remains fail-closed for missing,
mismatched, unpublished, or unresolved owner facts.

Canonical pattern environments are the intended partial-pattern identity for the
shapes 3A supports. The environment includes pack expansion markers, a stable
requires-clause identity, and a declaration identity for parameter concept
constraints, so pack, scalar, and constrained declarations with identical
normalized argument patterns get distinct environments. Top-level non-type,
pack, and concept-constrained pattern arguments now publish environments as
well. Pattern
`StructTypeInfo` records are registered by that environment, and
partial-specialization instantiation prefers that record; the
synthesized name is only a fallback for patterns whose environment is not
published. Synthesized `$pattern` names currently carry a per-declaration ordinal
so colliding patterns do not share a type-table key; that is a temporary bridge,
not semantic identity. Remaining work is to extend environment coverage, key the
remaining pattern schemas by identity, and remove the name fallback.
`TemplateDeclId`-keyed registries and facade lookups remain boundary 6.

## Remaining 3A work

1. **Make `TypeId` the conversion currency.** Finish replacing syntax-facing
   conversion ranking with structural planning. Remove compatibility selection
   where canonical import and declaration publication cover the source;
   implement substitution-aware ranking for unsupported callable conversions and
   user-defined constructor paths; complete derived-to-base and callable tails.
   Keep compatibility only for shapes the canonical importer or declaration
   bridge cannot represent, and audit those boundaries before deleting them.
   Conversion function templates (for example `template<class U> operator U&()`)
   now use the active sema conversion selector from header-only overload
   resolution so target-directed deduction is available without duplicating
   template deduction in the canonical planner ([over.match.ref]/1,
   [temp.deduct.conv]). The bridge applies only to reference destinations with
   distinct source/target type indices and rejects lvalue results binding to
   rvalue references. With canonical class lvalue-reference arguments already
   covering the nested-conversion regression, this bridge lowers
   `canonical_conversion_compatibility_fallback` on the three implicit-assignment
   regressions from 8 to 6 and on the implicit copy/move ODR regression from 7
   to 3, with no diagnostic-contract changes.
   Class-to-non-class reference binding now ranks through the canonical
   user-defined conversion selector ([dcl.init.ref]/5, [over.match.ref]/1)
   instead of the syntax compatibility planner. On MSVC this lowers the
   `ast_to_ir_semantic` migration counter on the implicit copy/move ODR
   regression from 42 to 40; the clang target still reports 42, so the shared
   baseline stays at 42. Diagnostic contracts are unchanged.

   A non-class argument initializing a class parameter now consults the
   published converting-constructor schema before the syntax compatibility
   tail ([over.match.copy]/1). A `Derived*` to `Base*` argument now resolves the
   declared class identities and published base graph directly ([conv.ptr]/3),
   lowering `canonical_conversion_compatibility_fallback` on the focused
   compatibility tail test from 3 to 1.

   An enum lvalue used as a by-value builtin argument now strips the source
   lvalue marker before canonical planning ([conv.lval]/1, [conv.prom]/4), so
   the enum-to-underlying-type promotion is ranked canonically. Alias spellings
   of the enum are resolved before that classification, so typedef/using aliases
   follow the same path; `test_canonical_alias_enum_by_value_conversion_ret0.cpp`
   pins that case. This takes `canonical_conversion_compatibility_fallback` to
   zero on the fixed-enum reference-temporary overload regression.

   Lvalue-to-rvalue-reference binding for identical class types is now decided
   before the syntax compatibility planner ([dcl.init.ref]/5.2), so the rejected
   shape is not counted as a fallback. This takes
   `canonical_conversion_compatibility_fallback` to zero on the
   canonical-constructible-args and three direct-call implicit-assignment
   regressions, and from 3 to 2 on the implicit copy/move ODR regression.

   Same-record reference argument planning also covers rvalue references and
   xvalue-to-const-lvalue binding ([dcl.init.ref]/5): an lvalue never binds to
   `T&&`, while an xvalue binds with exact or qualification-adjusted rank. This
   lowers `canonical_conversion_compatibility_fallback` on the three
   direct-call implicit-assignment regressions from 6 to 2 each.

   The canonical planner handles class lvalue-reference arguments where the
   required facts are published. Same-record bindings preserve the qualification
   rank used by member and free operators. For unrelated classes, the planner
   uses the published base graph before checking conversion functions and
   converting constructors. Semantic overload resolution deduces conversion
   templates against the target. The fallback baseline for
   `test_full_specialization_nested_conversion_ret0.cpp` is zero, and
   `test_canonical_unrelated_class_reference_deep_base_ret0.cpp` verifies
   that an inherited conversion binds the original member through 96 base levels.

   Conversion-operator value tails now reuse the imported return and target
   `TypeId`s for exact matches, builtin conversions, and supported callable and
   class-value conversions. Reference tails use the canonical reference-argument
   planner for exact, qualification, derived-to-base, pointer, builtin, and enum
   shapes before compatibility is considered. A runtime regression checks that an
   instantiated conversion returning `short` wins by promotion over one returning
   `long long`. Pointer qualification adjustment, object pointer to `cv void`,
   pointer to `bool`, and array decay value tails now come from the structural
   planner, so the syntax compatibility path is only reached for pairs that
   planner rejects;
   `test_conversion_operator_pointer_qualification_tail_ret0.cpp` pins the
   qualification-versus-exact ranking, the `void*` tail, and nested pointer
   qualification. Explicit `static_cast` qualification validation consumes the
   same canonical decomposition for reference, array, and pointer-to-member
   components, with the publication-independent identity shape as its
   `UnmigratedNominal` fallback; it stays a cast-site legality check rather than
   a conversion planner. By-value argument conversion now strips the lvalue
   value-category marker for non-callable object pointer sources whose target is
   `bool`, so pointer-to-boolean candidates use the structural planner.
   Function and member pointers passed to `bool` now use their imported `TypeId`s
   for the lvalue transformation and boolean conversion. The callable argument
   regression checks null and non-null values, exact overload ranking, and a
   function signature with a 48-level pointer argument.
   The same planner uses the nominal import bridge for class pointers passed
   to `bool`. Pointer-to-boolean conversions lose ties with other standard
   conversions under `[over.ics.rank]/4.1`; arithmetic-to-boolean conversions
   keep their ordinary rank. The class-pointer regression covers aliases,
   references, a 48-level pointer type, and a base-pointer overload.
   The derived-to-base argument planner strips lvalue and cv wrappers before
   consulting the published class graph while still checking pointee cv under
   `[conv.qual]`. The class-pointer regression now has zero compatibility
   fallbacks and exercises both a non-primary base offset and null preservation.
   Viable derived-to-base pointer conversions carry the destination class
   `TypeId` into overload ranking, including after array decay ([conv.array]/1).
   The published base graph prefers `Mid*` over `Base*` for a `Derived*`
   argument when `Mid` derives from `Base` ([over.ics.rank]/4.4.1).
   `test_canonical_closer_base_pointer_overload_ret0.cpp` covers a class-template
   base, pointee cv, and array decay.
   `test_canonical_unrelated_base_pointer_overload_e1701.cpp` keeps unrelated
   bases ambiguous even at different inheritance depths.
   `test_canonical_lvalue_object_pointer_bool_conversion_ret0.cpp` pins exact,
   multi-level, cv-qualified, and cv void pointer-to-boolean conversions. The
   existing pointer, cv void pointer, and array-decay regressions lower their
   fallback baselines. Builtin object-pointer arguments use the canonical
   pointee qualification and shape checks, including rejected conversions
   from const void pointers. The planner distinguishes builtin scalars from
   pointer targets and preserves null pointer constant conversion. The
   by-value pointer regressions have zero compatibility fallbacks, and the
   scalar-to-pointer regression checks scalar overload rejection and a
   pointer-depth mismatch across 96 indirections.
   Alias declarations now preserve the instantiated target's qualifiers and
   apply each written pointer wrapper to its ordered declarator.
   `test_alias_template_outer_pointer_suffix_ret0.cpp` checks canonical type
   identity, a 96-level declarator, and overload selection for one and two
   pointer levels to the same record.
   Forwarding alias templates compose their written outer declarator with the
   substituted alias target, so `DoublePtr<T> = Ptr<T>*` keeps both pointer
   levels and their cv-qualification.
   `test_alias_template_dependent_forwarding_pointer_ret0.cpp` checks canonical
   identity, cv-qualified pointers, and overload selection at one versus two
   levels; `test_alias_template_dependent_forwarding_pointer_deep_ret0.cpp`
   exercises a 96-level nested alias chain; and
   `test_alias_template_dependent_forwarding_pointer_to_reference_e1001.cpp`
   keeps the pointer-to-reference diagnostic.
   Namespace-scope alias declarations consume a trailing cv-qualifier on the
   alias name and sink it onto the denoted pointer object, so
   `using Qualified = Pointer const;` denotes `int* const` instead of failing
   with an expected-semicolon diagnostic.
   `test_alias_trailing_cv_ret0.cpp` verifies trailing and leading spellings,
   volatile and combined cv, a short alias chain, and controls distinguishing
   `int* const` from `const int*`.
   Member alias declarations sink a trailing cv onto the denoted pointer object
   and promote the alias target to an ordered declarator, so `using Q = P const;`
   in a class denotes `int* const` both as the unqualified `Q` inside the class
   and as `Class::Q` outside. `test_member_alias_trailing_cv_ret0.cpp` verifies
   both lookup forms, leading and trailing spellings, volatile and combined cv,
   a short alias chain, pointer-cv versus pointee-cv controls, and runtime
   overload dispatch that distinguishes `int* const` from `const int*`.
   A globally spelled namespace alias now materializes its alias chain from the
   resolved declarator components, so `::Trailing` keeps the pointer-level cv
   of `using Trailing = Pointer const;` instead of collapsing to `int*`.
   `test_qualified_alias_pointer_cv_ret0.cpp` verifies unqualified and
   `::`-qualified spellings, const/volatile/combined cv, alias chains, and
   pointer-cv versus pointee-cv controls through compile-time checks and a
   runtime overload.
   Qualified lookup of a specialization's member alias preserves the deduced
   pointer layers and their cv ([dcl.typedef], [dcl.ptr]/1). Instantiation keys
   also distinguish object pointer arguments with different per-level cv, so
   `Select<int, short* const>::Bound` and `Select<int, short* volatile>::Bound`
   keep their respective qualifications. The positive regression checks
   alias chains, multiple pointer levels and a reference to a const pointer.
   `test_partial_member_alias_const_pointer_reassignment_e1318.cpp` pins the
   const-object assignment diagnostic for the qualified alias.
   Class-pointer tails rank through the published canonical base graph, check
   access after selection, and preserve null for fixed-offset and virtual-base
   adjustments in lowering. Calling an inherited conversion operator adjusts the
   receiver to the selected member's declaring subobject, including a nonzero
   non-virtual base offset and a runtime virtual-base offset; accessibility is
   checked after ranking, so the layout adjustment itself ignores access.
   Conversion candidates from non-public bases now participate in ranking, and
   the selected receiver's inheritance access is checked afterwards using the
   same member, friend, and enclosing-class context as member access; a public
   using-declaration that exposes the conversion member also exposes its base,
   including intermediate bases.
   By-value call annotation reuses the ranking selector for dependent
   conversion operators such as `operator T*()`, preserving the selected
   function and base-pointer adjustment through lowering. Ref-qualified
   conversion operators now use the source expression's value category in
   annotation, reference binding, and constructibility ranking. Conversion
   function templates are instantiated and annotated for explicit and implicit
   conversions, including operators inherited through public and public virtual
   bases and through template bases resolved during instantiation.
   Reference-returning conversions now keep the converted object's address when
   binding reference variables, explicit reference casts, and reference return
   statements, for non-template operators as well. Conversion function templates
   whose return type names a class-template-dependent pointer alias now preserve
   array-to-pointer decay for member-array return operands when the body is
   instantiated, so built-in subscript lowering sees the pointer result.
   Conversion templates whose return type names a class-template-dependent
   array-reference alias now keep the array bound through alias substitution,
   so built-in subscript candidate seeding sees a pointer target.
   `test_subscript_conversion_template_dependent_array_alias_ret0.cpp` checks
   one- and two-dimensional bounds, writes, and the reversed subscript form
   alongside a pointer-alias control, and
   `test_subscript_conversion_template_dependent_array_alias_deep_ret0.cpp`
   drives the same alias substitution through a 96-level forwarding chain.
   Instantiated class templates now emit their vtable or hidden virtual-base
   table initialization from the synthetic default constructor, so virtual
   dispatch and conversions reached through a template base use the
   most-derived offsets instead of reading uninitialized dispatch storage.
   Non-template conversion operators returning an lvalue reference are viable
   for lvalue reference parameters, with the less cv-qualified reference
   winning overload ranking and const-removing results staying rejected.
   Conversion function templates participate in overload ranking for calls,
   constructor arguments, and explicit conversions. Deduction runs over the
   canonical conversion type and expands alias patterns, supporting multiple
   parameters, defaulted type and non-type parameters, and pointer, reference,
   rvalue-reference, and array results; array results decay through the
   `ArrayToPointer` tail. Associated constraints are checked before
   instantiating the selected body. Reference-returning templates preserve the
   converted object's address, and a value result can materialize a temporary
   for `const T&` or `T&&`. Template and non-template conversion operators are
   ranked together: direct lvalue-reference binding wins first, then the
   trailing standard conversion rank, with the non-template preferred when the
   sequences are otherwise indistinguishable. Object-pointer targets use the
   same ranking, including templates that deduce a cv-qualified pointee.
   A conversion function template whose result is an alias to an array
   reference with a dependent bound now publishes the alias target as a
   canonical unknown-bound array pattern instead of failing the alias target
   import. Canonical template deduction binds that bound from the concrete
   extent of the argument array, so the dependent bound reaches the
   conversion result as a published non-type argument rather than a rigid
   alias pattern. `test_conversion_template_dependent_array_bound_ret0.cpp`
   pins the deduced bound across several element types and extents.
   Array-to-pointer decay for multi-dimensional pointer-element arrays now
   promotes the decayed type to its ordered spine, placing the outer pointer
   before the row array and the element pointer inside it, so
   `auto p = T* rows[M][N]` uses the row stride. Parameter adjustment now keeps
   every stored extent as an inner pointee bound when the outer bound is
   unsized, so a decayed argument also matches `T* rows[][N]`.
   Member-template return substitution now carries the pointer-to-member owner
   identity and recovered ordered declarator into the instantiated result, so
   member-object, member-function, and free-function pointer targets rank
   through the canonical tail plan and prefer an exact non-template operator.
   Conversion value tails now route every member-pointer pair through the
   canonical member-pointer plan, including differing owners, so a derived-to-
   base member-pointer result is rejected while the valid base-to-derived
   direction stays viable. Direct member-object-pointer copy-initialization,
   return, and call-argument conversions consume the same plan and lower the
   published base-subobject adjustment; the inverse and virtual-base directions
   fail closed. Materializing a canonical member pointer target restores its
   published owner identity, address-of and cast forms publish their member
   pointee, and a failed struct-to-member-pointer copy-initialization reports
   `NoMatchingConversion` instead of silently lowering as a null pointer.
   Member-object pointer access takes the selected member's category and size
   from the member-pointer expression's published pointee type, so
   `double d = object.*pointer` no longer loads a word-sized value.
   Member-object pointer identity now covers flat declarations at scalar,
   pointer, and record pointee shapes, address-of expressions, and
   `static_cast` results. Canonical import keeps the pointee's own pointer
   levels and binds nominal pointees; auto deduction retains the owner. Global,
   `static`, and `constexpr` member-pointer initializers now store the same
   declaring-owner offset as local initialization, and assignment and explicit
   `static_cast` apply the published base-subobject adjustment. Member-object
   access adjusts the object address to the member's declaring owner before
   applying the offset, including `->*` and `this->*`, so direct base-owner
   access and inherited members use the same canonical base graph. Dependent
   and conditional member-pointer operands keep a guarded flat fallback until
   their structural identity is published. Access through a virtual or
   inaccessible base is diagnosed instead of silently reading the wrong
   subobject. An array of member-object pointers keeps its extents outside the
   member-pointer element, and address-of a pointer-to-array member publishes
   that member's complete pointee, so `sizeof` and array-reference binding use
   the member shape rather than a single pointer word. Address-of and auto
   deduction for an array member publish the array as the member-pointer
   pointee, including the ordered `int (C::*p)[N]` declarator, so `.*` access
   lowers as an array. Call arguments that pass a pointer whose pointee is an
   array to an array-reference parameter bind the pointer value as the array
   address instead of the pointer object's storage.
   Explicit conversion-function templates retain their explicit flag through
   member-template instantiation, so copy-initialization rejects them with the
   existing explicit-conversion diagnostic while `explicit(false)` remains
   implicitly usable. Dependent `explicit(condition)` operands on
   conversion-function templates are substituted and evaluated during
   member-template instantiation, so the effective explicit flag follows the
   deduced conversion target. Non-template conversion functions in class
   templates evaluate the same condition with the enclosing class arguments.
   A non-deferred alias base that names a concrete record is resolved during
   class instantiation, so inherited conversion templates and operators
   contribute candidates inside dependent conversion contexts.
   A deferred member base such as `T::Base` now resolves its substituted owner
   through the centralized qualified-name split and member-chain resolver before
   it contributes conversion candidates; unresolved bases stay excluded.
   `test_conversion_function_template_deferred_member_base_ret0.cpp` covers the
   dependent read, implicit conversion, and explicit cast paths, and
   `test_conversion_function_template_deferred_member_base_deep_ret0.cpp`
   resolves an 18-level deferred member-base alias chain under the normal
   parser recursion limit.
   Converting-constructor arguments now rank their published `TypeId` standard
   conversion plan instead of counting viable constructors. A strictly better
   nested constructor is selected, rank ties defer to the compatibility
   resolver, and a better deleted or inaccessible constructor rejects the
   conversion. A selected scalar-to-class parameter conversion propagates the
   nested constructor's nothrow result into the outer nothrow query, while an
   undecidable nested conversion keeps the query deferred.
   Implicit conversions supplied by two different converting constructors stay
   indistinguishable: [over.ics.rank]/3.3 orders user-defined sequences by a
   standard conversion sequence only when they contain the same conversion
   function or constructor, so the leading parameter rank must not order
   distinct constructors and the call stays ambiguous.
   `test_conversion_distinct_converting_constructors_ambiguous_e1701.cpp` pins
   that rule against ranking the leading sequence. Both implicit-conversion
   probes return a `ConversionPlan` rather than a bare yes/no, so "the canonical
   schema proves no conversion" and "no canonical answer exists" stay separate
   while the `UserDefined` shape is shared with the compatibility routes.
   A user-defined conversion plan carries the selected conversion function or
   constructor identity, and its second standard conversion sequence is ranked
   only for a shared identity, so distinct conversion functions and distinct
   converting constructors stay ambiguous. Two sequences that share one
   constructor are ranked by their second sequences, including the reference
   binding of the constructed prvalue. A selection made by the compatibility
   declaration bridge reports the canonical owner `TypeId` and schema index of
   that same constructor, so a constructor template that the canonical schema
   cannot select still compares under one identity. Selected conversion function
   templates key their identity by `TemplateDeclId` and canonical deduced
   arguments, with the declaring-class specialization included for cloned
   members. Selection distinguishes different declaring specializations even
   when the member arguments match. Conversion templates declared in a nested
   class instantiated from a primary class template use the same selector and
   key, with the nested record carrying its enclosing specialization. Their
   definitions replay through member-template instantiation.
   `test_conversion_function_template_nested_specialization_ret0.cpp` checks
   writes through converted references in two outer specializations. The native
   identity check verifies distinct conversion keys for those nested owners
   with the same member declaration and deduced `int` argument.
   `test_conversion_shared_converting_constructor_second_sequence_ret0.cpp` pins
   the shared-constructor winner, while
   `test_conversion_distinct_conversion_functions_ambiguous_e1701.cpp` and
   `test_conversion_shared_constructor_by_value_and_reference_ambiguous_e1701.cpp`
   pin the indistinguishable cases. Residual identity gaps are tracked in
   [known issues](KNOWN_ISSUES.md#user-defined-conversion-identity-gaps).

2. **Migrate remaining flat consumers (independent parallel track).**
   - Constructibility: zero-argument variants and published record facts are
     canonical. The argument-bearing record query resolves exact matches,
     supported scalar and reference conversions, same-class by-value arguments,
     publicly derived by-value arguments whose base publishes a usable public
     copy or move constructor, unrelated class arguments with exactly one viable
     non-explicit public converting constructor, and omitted default arguments
     from published constructor schemas. Residual fallback shapes are tracked in
     [KNOWN_ISSUES](KNOWN_ISSUES.md). The nothrow query consumes published
     default-exception facts, including class constructor-call defaults with
     omitted nested defaults, one scalar-to-class parameter conversion with its
     known-throwing result, noexcept call-expression defaults, and the
     `NothrowDestructible` record fact. Implicit copy/move candidates
     cannot obscure a builtin argument's
     better direct converting constructor. Constructor schemas retain ellipsis
     and rank extra arguments through the ellipsis conversion sequence, including
     class types. Passing a class through `...` is conditionally supported, so
     constructibility adds no copy/move requirement and the selected
     constructor's exception specification decides the nothrow answer. Dependent
     extra arguments still defer. Non-public candidates now participate in
     canonical overload ranking, so an inaccessible better match is not replaced
     by a worse public candidate. Direct conversion-operator argument
     conversions rank the operator result into the parameter, including
     operators declared on non-virtual bases, so an inaccessible or deleted best
     operator rejects the constructor instead of deferring. The constructor
     parameter class fallback now reapplies the declared reference, pointer, and
     array shape, so a user-provided reference parameter keeps its reference
     identity in the published schema. Deleted general constructors now retain
     their access and parameter identity and publish as rankable deleted
     candidates. Primary, top-level partial, and member class-template partial
     instantiations clone and substitute deleted constructor parameters, and
     selected partial specializations publish them with the rest of the
     constructor schema. `test_canonical_partial_deleted_ctor_ret0.cpp` covers a
     top-level deleted exact match, a deleted dependent parameter, and a separate
     default constructor. `test_canonical_member_partial_deleted_ctor_ret0.cpp`
     covers the same member-partial shapes plus deleted copy and move
     constructors.
   - Constructor-candidate matching is consolidated into one canonical service
     with a tri-state result and policy-driven rules, including literal-only
     call-default selection, the overload-resolution converting-constructor
     probe, and per-candidate schema status with arity-scoped deferral. The
     canonical member-function schema now supplies unary, binary, and assignment
     operator lookup plus user-defined conversion lookup, mapping stored member
     ordinals back to declarations for conversion ranking. Conversion operators
     now carry their canonical conversion target in that schema instead of
     relying on the legacy return type.
   - Template argument and substitution storage: move lazy constraint lookup from
     name-based parameters to depth/index parameters, and finish canonical
     preservation through NTTP reconstruction, deferred bases, stored arguments,
     member aliases, and non-projectable ordered declarators. Member
     class-template base lists now accept pack-expanded bases such as `List : U...`,
     and a selected partial owner resolves its own nested member class templates
     instead of falling back to the primary owner's template. Class-type static
     constexpr member arguments now evaluate their brace initializer through the
     aggregate-construction path, so the typed value identity participates in
     outer specialization matching. Ordinary call candidate sorting now uses the
     canonical `[temp.deduct.partial]` comparison as a tie-break when structural
     specificity scores are equal, and non-SFINAE tied candidate sets fail closed
     when no unique maximal template remains instead of using lookup order. Alias
     targets now promote their flat
     pointer/reference shape to the ordered declarator spine before substitution,
     so pointer-to-reference alias instantiations are diagnosed while valid
     reference-to-pointer aliases still resolve. Complex member-type bases now
     have 1,024-level stack coverage for both member-template segments and
     member aliases whose target is another alias, alongside the existing
     concrete pack-expanded and nested-class chains.
    - Conditional array decay, builtin unary `*`/`&`, builtin `->`, and builtin
      `new`/`new[]` now export canonical identities but still have documented flat
      projection refresh, nested-class, or unmigrated-shape gaps. Finish those
      consumers and remove the flat pointer/array fields they retain.
    - A first split migrates array-of-pointer element sizing in array subscript
      lowering and `setMaterializedTypeSpecifierSize` from flat `pointer_depth()`
      to `runtime_pointer_depth()`. Signature matching now skips the flat
      pointer-level comparison when both types carry ordered declarators, and
      range-for iterator pointer reconstruction prepends a pointer to the ordered
      spine instead of rebuilding flat depth. Function parameter adjustment now
      decays an outer ordered array component before lowering, preserving inner
      pointer-to-array layers such as `int (*cells[2])[4]`. Alias return types no
      longer apply the alias declarator spine twice, and projectable
      pointer-to-array call returns publish the flat pointee shape so
      subscripting uses the row stride. Non-projectable ordered spines remain
      deferred elsewhere.
   - Type identity equality and hashing now share one canonical structure built
     from outer-first declarator components and a terminal kind (builtin,
     record/enum `EntityId`, callable signature, class-template specialization,
     or the opaque `TypeIndex` fallback). A typedef and its underlying type
     compare and hash the same, distinct specializations and per-level pointer cv
     stay distinct, and the hash never uses a canonical `TypeId`, so
     `DependentExpressionTable` interning and the class-template identity vectors
     in `Parser_Templates_Class.cpp` no longer depend on the flat projection or
     on whether a nominal layout is published. The native
     `Type identity hashes canonically and equal implies equal hash` regression
     pins the equal-implies-equal-hash pair and the interning consumer; opaque
     terminals remain in [KNOWN_ISSUES](KNOWN_ISSUES.md).
   - Interleaved pointer/array member storage now sizes and aligns from the
     ordered declarator spine, and constexpr member typing prefers the published
     member `TypeId`. Local array objects also allocate from the ordered element
     count and element size, and references to such arrays identify the array
     address rather than dereferencing it as a value. Value `auto`, `auto&`, and
     `auto*` deduction keep the ordered spine through array decay and address-of,
     and array-object lowering reads the published canonical `TypeId`
     instead of the ordered spine. Instantiated reference-to-array parameter
     bounds are materialized onto the type specifier so canonical identity sees
     the array. Array-member lvalue-address lowering now emits the member address
     for every array member, so direct member-array reference arguments receive
     a real address. Scalar-member lvalue-address lowering emits the same
     address, so a `.*` receiver built from a member access adds the
     member-pointer offset to the subobject instead of an unemitted temporary.
     Conditional array branches consume their annotated
     array-to-pointer conversion without re-dereferencing the address temp,
     subscript lowering treats pointer-to-array declarators as scalar pointers
     rather than array objects, builtin unary `*` consumes the canonical
     indirection result, and pointer arithmetic scales by the canonical pointee
     size after ordered array decay. Value `auto` initialized from a
     dereferenced function pointer now applies function-to-pointer decay, and
     bare `*array` forms the first element address that reference and value
     initialization expect; `test_callable_copy_indirection_ret0.cpp` covers
     both direct function pointers and arrays of them. Built-in pointer comparisons classify each
     operand through `canonicalPointerShape` and widen pointer operands to the
     target pointer width, `[expr.add]` infers its result after the canonical
     array-to-pointer decay so a direct `values - other` comparison carries the
     same operand type as a named intermediate, and namespace-scope
     pointer-to-array relocations step by the canonical pointee object.
     Identifier and qualified-global array
     detection now consume the sema canonical predicates instead of projection
     fields. A published member-pointer access adopts that member's canonical
     type, and a published class-to-pointer subscript conversion adopts the
     pointer's pointee. A pointer with no structural pointee still peels one
     flat level. The parser-time constant-expression evaluator now normalizes
     the reversed built-in subscript spelling `i[array]` to `array[i]`, and
     identifier arrays retain their origin through array-to-pointer decay so
     pointer arithmetic, pointer subscripts, and direct dereference of pointer
     variables initialized from arrays evaluate. Other flat readers still need
     migration before the projection fields can be removed.
   - TypeId shape queries, `requireCanonicalShape`, the flat-reader gate, sampled
     import-gap telemetry, published class/enum array import, and every
     array-extent consumer are on main. The flat-reader inventory is 804
     reads across 67 files; the gate counts alias accessors and only goes down.
     `requireCanonicalShape` throws on a non-Supported import and during
     speculative parsing. Production speculative parsing is not the scratch
     transaction. sizeof reads a projected array extent through the canonical
     array shape: an alias whose declared target is a template parameter keeps
     that parameter's structural identity through alias resolution, and an
     explicit array template argument keeps the omitted outermost bound distinct
     from a sized array through storage, materialization, and canonical import.
     Unknown-bound arrays answer "no object size" instead of an element-sized
     flat read, and a function-template parameter is only canonicalized as a
     builtin when its spelling really is a builtin, so an explicit `int[]` or
     `long long[][3]` argument reaches `sizeof` and requirement validity as an
     array. `sizeof(identifier)` of a declaration with an omitted bound reads
     the declaration's complete type through the same canonical array extent
     query in codegen and constant evaluation, so `int a[]` and
     `long long g[][3]` reject instead of reporting an element or inner-array
     width. A misplaced omitted bound is diagnosed at the bracket in
     declarators, type-ids, and template arguments instead of collapsing to
     `T[]`. An ordered-declarator sizeof operand now takes every array extent
     that can change the total from the canonical leading array shape: only
     arrays outside the outermost pointer multiply the object size, and a
     pointer-only spine is 64 bits. `getTypeSpecSizeBits` no longer reads
     `DeclaratorComponent::payload` for any ordered spine, so the declarator
     spine is not a second size authority. An unknown outer bound, or an
     ordered operand that needs an outer array extent and whose canonical
     import is unmigrated, has no object size and is rejected by the
     sizeof-operand rule instead of falling back to the payload; see
     [known issues](KNOWN_ISSUES.md#ordered-declarator-size-fails-closed-when-the-canonical-import-is-unmigrated).
     Struct-member layout still reads the outer array components for the
     element count it publishes as member `array_dimensions`, but it is not a
     sizeof path and the element size it multiplies already comes from the
     canonical query.
     Simple requirements consume the same sizeof-operand rule as the sizeof
     expression sites instead of a second validity check. The omitted-bound bit
     still lives on four legacy template-argument representations until
     boundary 6; see
     [known issues](KNOWN_ISSUES.md#omitted-array-bounds-live-on-four-legacy-template-argument-representations).
     Pointer presence, depth, and per-level cv now come from one canonical query,
     `canonicalPointerShape`, which reports one shape for callable pointers
     (depth 1) and member pointers (depth 0 plus a member-pointer fact). The flat
     derived-shape projection writes that shape in the flat innermost-first
     order. The compatibility projection still encodes a callable's pointer in
     its category and a member pointer as one level, so 153 of 22,746 sampled
     Supported imports have a different raw flat depth. See
     [known issues](KNOWN_ISSUES.md#flat-pointer-depth-still-differs-from-the-canonical-pointer-shape).
     `__is_same` no longer re-implements the compare from a flat depth count in
     codegen, and substitution keeps every pointer level's cv, so the
     `int* const*`/`int**` wrong answer is gone. `are_types_compatible` (lambda
     return-type deduction) and `sameTypeSpecifierShape` (function-template
     signature keys) now decide from canonical identity when both operands
     publish one, and keep the flat compare only for shapes with no publishable
     identity. The constexpr operator-overload compare consumes the shared
     signature-shape compare. The template-expression equality and hash
     helpers use the same publication-independent declarator and terminal
     identity, with
     [legacy indexes for opaque terminals](KNOWN_ISSUES.md#opaque-type-identity-terminals-still-fall-back-to-typeindex).
     Derived pointee and element reads: the flat array-element peel in
     `arrayElementType` (51 Supported calls, canonical element matched the flat
     peel) and the range-for array element peel (12 Supported calls, same match)
     now import with `requireCanonicalShape` and project the canonical element
     back onto the flat depth and extents those consumers use. The flat-reader
     count for `AggregateElementCursor.h` went from 4 to 1; the range-for site
     still reads `array_dimensions()` to choose the empty-bound branch.
     `test_derived_array_row_ret100.cpp` returns 100 from a range-for over
     `int[2][2]`, and dropping the remaining row bound changes that result.
     Indirect call dereference (3 of 4 imports `UnmigratedNominal` struct
     pointer), arrow pseudo-destructor (a struct pointer main accepts is
     `UnmigratedNominal`, so requiring the canonical pointee throws),
     member-access dereference (no suite hits), the flat member-pointer pointee
     fallback (no suite hits), and the QualLookup member-pointer result (61
     Supported imports with no canonical pointee, plus `UnmigratedCallable`) stay
     on the flat read. See
     [known issues](KNOWN_ISSUES.md#derived-pointee-and-element-readers-are-only-partly-canonical).
     The constexpr pointer-payload slice is closed. `ConstExprEvaluator.h` no
     longer reads the alias projection: same-type constexpr object reuse decides
     from `canonicalTypeSpecifierIdentityEqual` over the two object types, so a
     typedef spelling of one record still shares and a different record, a
     per-level pointer cv, or a different array extent does not. The evaluator
     takes alias-resolved array extents from `copyRequiredArrayExtents` for the
     element-count, `sizeof` sub-array, and default-initialization queries, and
     asks the runtime-representation query `runtime_pointer_depth()` for the
     pointer-object tests in array-to-pointer decay, integer promotion, and null
     dereference. Per-file reads are 13 in `ConstExprEvaluator_Core.cpp` and 0 in
     `ConstExprEvaluator.h`. The cast pass-through and const_cast validation now ask
     `canonicalSimilarIgnoringCvAndRef`, the [expr.const.cast]/3 operand rule:
     the pointer, array, and member-pointer components must be identical, cv is
     ignored at every level, and references are stripped. Shapes the importer
     leaves `UnmigratedNominal` use the same rule over
     `canonicalTypeSpecifierSimilarIgnoringCvAndRef`, their publication-independent
     identity structure, so a namespace-scope struct pointer const_cast keeps
     working. The remaining readers are the flat result-shape peels that write
     `EvalResult.exact_type` (subscript result, arrow access, unary `*`), the
     `StructMember` payload writers for the structural value and member type
     spec, and `sizeof`'s class-member bound expressions.
     `Parser_Templates_Function.cpp` keeps its three reads because it copies
     `TypeInfo::TemplateArgInfo` into a `TemplateTypeArg` for the legacy registry
     lookup. See
     [known issues](KNOWN_ISSUES.md#flat-pointer-and-array-fields-are-still-required).
     Boundary 12 is the later constexpr value model; this work did not change
     `EvalResult`.
   - `Parser_Expr_QualLookup` now asks `runtime_pointer_depth()` for its
     pointer-object tests, compares ternary pointer shapes through the shared
     `has_same_pointer_shape` helper, and builds the `new` result by decaying the
     ordered declarator spine instead of rebuilding a flat extent list. Member
     access on an interleaved member such as `int* (*)[3]` replaces the outermost
     ordered pointer wrapper instead of reading a missing flat level, which was
     undefined and crashed the compiler. Ten readers remain, each annotated with
     the shape that still forces the projection: unordered array dereference, the
     indirection pointee-array marker that a flat peel leaves behind, array-alias
     return preference, dependent member-pointer access whose published pointee
     arrives only at instantiation, lambda return-type compatibility, and
     diagnostic spelling. Replacing member-pointer access with sema's published
     pointee was tried and reverted, because a dependent
     `decltype(pointer->*member)` has no published pointee while the enclosing
     template is still being parsed. `test_member_access_interleaved_pointer_member_ret42.cpp`,
     `test_member_pointer_access_pointee_shape_ret42.cpp`, and
     `test_new_and_conditional_ordered_pointer_shape_ret42.cpp` pin the migrated
     shapes.
   - Lambda and function trailing return types now consume pointer, reference,
     and grouped pointer-to-array abstract declarators with the shared type-id
     helper, so `[]() -> int*` and `-> int (*)[4]` reach the body instead of
     failing at the brace. Member access through unary `*` now resolves
     `operator*` first, so `(*wrapper)->member` and `(**wrapper).member` lower
     through member or free overloads instead of treating the wrapper as a
     built-in pointer. Lambda return deduction now keeps lambda parameters and
     captures in scope while inspecting return expressions and recovers static
     local and local declaration types from the body, so `return &value;`
     publishes a pointer return instead of defaulting to `int`. Address-of on
     an explicit or capture-all by-reference capture now reuses the pointer
     stored in the closure instead of looking up the original local.
   - Class-scope using-declarations now retain their target base and member
     spelling on `StructDeclarationNode` and copy that metadata into
     instantiated class declarations. The source base-declaration ordinal
     survives instantiation, so dependent, alias-spelled, and pack-expanded
     bases restore nominated members without matching instantiated type
     spellings. Unary `+`, `-`, `~`, and `->` lookup, ordinary member-function
     lookup, data-member lookup, and static-member lookup consume it, so
     same-named base members are disambiguated by the using-declaration instead
     of all bases contributing candidates. Resolved indirect base targets are
     found by type identity across the reachable base graph.

3. **Complete importer and declarator coverage.** Partial-specialization bodies
   now reuse the ordinary anonymous-union member parser, so union fields and
   layout are published for selected specializations. An ordered declarator
   around an alias that is an array, reference, member pointer, or function keeps that
   wrapper as the inner type. A non-projectable ordered pointer dereference keeps
   that spine and yields an lvalue of the pointee, and a call or xvalue operand
   keeps the value category [expr.call] and [expr.ref] give it.
   `UnsupportedStaticMemberType` (1020) remains the fail-closed guard for
   canonical type families not yet imported, now pinned by
   `test_static_member_member_pointer_array_e1020.cpp`. Non-null object pointer
   arguments publish a target for a bare identifier, a namespace-qualified
   variable, a static member of a non-template class, and an element of a named
   array. Class-template instance static members and data-member addresses
   still need declaration identity in the constexpr payload. Instance entities
   need a key that distinguishes specialization arguments,
   which is boundary 6 registry work; do not substitute spelling for it. The importer
   remains fail-closed for them until that identity exists. Structural values keep
   their non-null object pointer
   members with the published target and element offset instead of collapsing, so
   a value that differs only in a pointer member or a neighbouring scalar member
   now instantiates a distinct specialization;
   `test_structural_pointer_member_identity_ret0.cpp` pins both, and a pointer
   member without a publishable target keeps the value non-structural rather than
   comparing equal by spelling. Nested anonymous unions additionally need the parser
   to stop flattening inner groups before any canonical representation can be
   added.
   Stamped template specializations now use the shared ordered declarator
   applicator. The native guard preserves inner array bounds and pointer CV,
   and checks that parameter adjustment decays only the outer array. Field
   substitution checks the owning specialization as well as the member's
   arguments before publishing a concrete type.

4. **Finish keying partial-pattern artifacts by canonical identity.** Supported
   partial patterns now register their `StructTypeInfo` under the canonical
   pattern environment, which includes pack expansion markers, requires-clause
   identity, and a declaration identity for parameter concept constraints.
   Concept type arguments now import as canonical `TypeId`s with parameter
   references alpha-normalized by index, and instantiation prefers that record.
   Top-level non-type, pack, and concept-constrained pattern arguments now
   publish environments. A selected member partial now materializes its
   enclosing-owner argument count explicitly, so the canonical
   `TemplateSpecialization` composes the instantiated owner instead of inferring
   a zero-length prefix from the member primary's parameter count; the member
   template-id arguments come from `TypeInfo::templateArgs()`. Constructor,
   field, and member-function schemas for such an instantiation are therefore
   keyed by owner, member primary, and member arguments together, and two
   instantiations that differ only in the owner or a non-type argument no longer
   publish conflicting schemas. A published environment is now the only lookup
   for the pattern record; the synthesized name is consulted only when no
   environment exists. Bare function-type pattern arguments now import as
   canonical `Function` nodes over the alpha-normalized return type and ordered
   parameter types, so partials such as `S<R(int)>` publish an environment for
   empty, concrete, and parameter-shaped parameter lists, and the pattern
   matcher compares the same signature before binding a parameter, so
   `S<int(long)>` no longer selects `S<R(int)>`. Plain function-pointer and
   function-reference pattern arguments now import the canonical callable plus
   its pointer or reference wrapper, so `S<T (*)(T)>` and `S<T (&)(T)>` publish
   an environment instead of taking the name-keyed fallback; a different
   signature selects another partial or the primary through the existing
   signature comparison. A multi-level pointer callable such as `S<T (**)(T)>`
   now publishes the canonical callable with both pointer levels observable,
   whether the parser records them as flat pointer levels or as a pointer-only
   ordered declarator. The matcher binds return and parameter names from the
   signature instead of re-binding them from the whole callable, so
   `S<int (**)(int)>` selects the partial, `S<int (**)(long)>` selects the
   primary, and the single-pointer and function-reference patterns stay
   distinct. Multi-level callable matching uses the structured return and
   parameter declarators after C++20 parameter adjustment. Each pointer
   level's cv travels from parsing through pattern publication, matching, and
   the instantiation key. `test_canonical_partial_callable_parameter_declarator_ret0.cpp`
   and `test_canonical_partial_callable_pointer_cv_ret0.cpp` distinguish
   `T (**)(T*)` and `T (*const *)(T)` from `int (**)(int)` and exercise their
   exact matches. Both fixtures pin zero pattern name fallback, and a native
   test verifies that each pattern record is keyed by its expected canonical
   environment. `test_canonical_partial_double_pointer_environment_ret0.cpp`
   covers unqualified double pointers, single pointers, and function references
   with zero name fallback. A function-typed parameter in a callable signature
   adjusts to a pointer for both a direct abstract declarator such as `T(long)`
   and an ordinary function-type alias. The canonical importer takes the return
   type from the structured signature so an alias publishes the adjusted
   parameter's identity. The direct and aliased function-parameter regressions
   verify exact selection, differing nested signatures, and zero name fallback.
   The parser handles nested direct parameter clauses on a worklist.
   A trailing signature parameter pack now consumes the concrete parameter tail
   in the matcher and publishes an environment with a declaration-identity pack
   marker, so `S<R(Args...)>` and `S<R (*)(Args...)>` select their partials, an
   empty pack matches, and a fixed-parameter pattern remains more specialized;
   `test_canonical_partial_signature_pack_environment_ret0.cpp` pins those
   outcomes and zero name fallback. A trailing pack can also wrap its type
   parameter in a declarator such as `T*...` or `T&...`. Each concrete
   parameter is matched against that declarator before the deduced types are
   bound as a group. `test_canonical_partial_wrapped_signature_pack_ret0.cpp`
   checks mixed and empty groups, exact element types, fixed prefixes, and
   repeated pack deductions. The native guard checks canonical publication and
   zero name fallback. A C variadic ellipsis after a scalar parameter is now
   recorded on the function signature independently of a template parameter
   pack expansion, so `R (*)(T*...)` stays distinct from `R (*)(T*)`;
   `test_template_argument_callable_c_variadic_identity_ret0.cpp` pins both
   the matching and the rejected fixed-arity control. Unconstrained class partials with one structured
   callable argument use bidirectional signature deduction for strict trailing
   pack ordering. The symbolic
   argument pack can match a parameter pack without satisfying any fixed
   parameter. [The ordering regression](../tests/test_canonical_partial_callable_pack_ordering_ret0.cpp)
   checks both declaration orders, empty and mixed tails, qualified pointer
   packs, and fixed-signature precedence while pinning zero name fallback. A
   native test exercises the same comparison through 4,096 nested signatures, and a focused
   comparator test pins symmetry, declaration-order independence, fixed-prefix and qualified-pack
   precedence. After candidate selection, the registry checks the selected
   partial against the other viable callable patterns. An incomparable match
   gives `AmbiguousClassTemplatePartialSpecialization` (#1821). The
   [pointer-first](../tests/test_incomparable_callable_pointer_reference_packs_e1821.cpp)
   and [reference-first](../tests/test_incomparable_callable_reference_pointer_packs_e1821.cpp)
   regressions pin the diagnostic. The
   [fixed-signature control](../tests/test_unique_callable_partial_among_incomparable_packs_ret0.cpp)
   verifies that a third partial can outrank both packs in either order. A
   [type-only use](../tests/test_incomparable_callable_packs_incomplete_use_ret0.cpp)
   can name the incomplete specialization through an alias or pointer, while
   [sizing an alias](../tests/test_incomparable_callable_packs_alias_sizeof_e1821.cpp)
   requires completion and diagnoses the same ambiguity. Declaration-only
   uses now leave an ambiguous callable-pack specialization incomplete:
   by-value function parameters, function declarations whose declarator is
   followed by `;` or `=`, and `extern` object declarations no longer request
   layout before the declarator is classified.
   `test_incomparable_callable_packs_declaration_only_ret0.cpp` pins the
   return-type, parameter, and extern-object forms while keeping the
   completion-required diagnostics.
   A reference on a callable's return type
   (`S<R& (T)>` or `S<R& (*)(T)>`) is now consumed by the template-argument
   parser and kept on the function signature rather than the callable wrapper,
   so a value-returning callable stays distinct and the pattern publishes its
   environment; `test_canonical_partial_reference_return_environment_ret0.cpp`
   pins exact selection, the mismatch control, and zero name fallback.
   A callable's dependent `noexcept(expr)` now keeps its interned ExprId in the
   canonical pattern environment instead of being rejected as an unresolved
   retained expression; the matcher compares that identity when both sides
   carry one, so a different exception specification cannot select the partial.
   `test_canonical_partial_dependent_noexcept_environment_ret0.cpp` pins the
   non-deduced plain-noexcept matches, the mismatched-signature and plain
   `noexcept` controls, and zero name fallback.
   Supported alias-template arguments expand by
   alias declaration identity before registration. The structural
   matcher and canonical importer consume the same expanded pattern, so a
   pointer alias such as `S<Ptr<T>>` matches `S<int*>` and reads its
   environment-keyed record.
   `test_partial_alias_pattern_environment_ret0.cpp` pins pointer and array
   patterns, equivalent alias spellings, and zero name fallback. An alias
   target that is itself an alias-template-id now expands through the same
   declaration-identity path before canonical import, so `Q<T> = Ptr<T>` and an
   equivalent alias reach one published environment. Verified by
   `test_canonical_partial_nested_alias_target_environment_ret0.cpp`, which
   checks identity-based selection and the environment-keyed
   deleted-constructor schema with zero name fallback. An alias target that
   contains a nested alias-template-id below an ordered template-specialization
   argument now keeps the dependent use's alias identity long enough to
   substitute use-site arguments before the nested alias is expanded, so
   `Wrapped<T> = W<P<T*>>` also reaches one published environment. Verified by
   `test_canonical_partial_nested_alias_arg_environment_ret0.cpp`, which checks
   selection against the expanded shape, an equivalent alias spelling, a primary
   control, and the environment-keyed deleted-constructor schema. Both
   target-analysis helpers fail closed when their traversal budget is exhausted.

   Concrete non-type arguments of an alias-template-id now publish the same
   canonical pattern identity as the expanded target. The alias use is
   materialized before pattern registration, so its syntax keeps the alias
   token while its TypeInfo carries the expanded specialization. The pattern
   argument expander restamps that syntax from the published primary and its
   canonical value arguments, and the canonical pattern importer carries value
   arguments through the same worklist frames as type arguments. Verified by
   `test_canonical_partial_non_type_alias_arg_environment_ret0.cpp`, which
   checks alias and expanded spellings reach one selection, an equivalent
   alias spelling, the environment-keyed deleted-constructor schema, and a
   distinct non-type value on the primary.

   A concrete use substitutes its nested alias argument as a
   complete type ([temp.alias]/2), so `Wrapped<int>` and `W<int**>` instantiate
   the same class. Nested partial deduction consumes the pointer layers written
   around the parameter ([temp.deduct.type]), so both spellings bind `T` to
   `int` and read the same `sizeof(T)` member. The template argument parser
   attaches each written cv qualifier to its pointer layer ([dcl.ptr]/1).
   [The concrete identity test](../tests/test_concrete_nested_alias_identity_ret0.cpp)
   checks equivalent and distinct types and passes an alias object to a function
   taking the expanded type.
   [The direct partial test](../tests/test_nested_partial_pointer_deduction_ret0.cpp)
   checks the bound type, pointer qualifications, primary selection, and the
   runtime member read.

   Normalize requires-clause constraints and extend
   canonical pattern import coverage for the remaining constraint and argument
   shapes, especially the callable wrappers and alias targets in
   [known issues](KNOWN_ISSUES.md#partial-patterns-without-a-canonical-environment-still-resolve-their-record-by-spelling),
   then remove the fallback. The per-declaration ordinal makes colliding
   pattern spellings unique as a bridge for the fallback and registry lookups,
   but it is not semantic identity and does not satisfy the parse-order or
   string-table-order exit criteria. Moving the
   remaining registries, specialization caches, and facade lookups to
   `TemplateDeclId` belongs to boundary 6; deleting name-based
   partial-specialization replay and selection belongs to boundary 8A.

5. **Close and mutation-validate the 3A exit criteria.** Prove independence from
   parser/context stacks, parse order, and string-table insertion order; cover
   the remaining pointer-to-member, function, dependent, and template families;
   and remove the flat pointer-level and array-dimension fields from migrated
   semantic paths.
   A native member-pointer regression independently reverses declaration and
   string insertion order, then checks owner and pointee identity after parser
   teardown. Function and member-function pointers with distinct parameter
   lists, interleaved pointer/array declarators including pointer-to-array and
   multidimensional arrays, records and class-template specializations with
   nested owner composition, and dependent names and dependent template members
   now have the same reverse-order, string-insertion, and no-parser
   reconstruction evidence, and the canonical runner rejects reintroducing a
   `Parser`, `SemanticAnalysis`, or member-context dependency into that harness.
   Function-signature pattern arguments now have the same evidence: two tables
   build the same return/parameter pattern in opposite order and with unrelated
   string insertions, the identities compare structurally, and paired negative
   controls reject a different parameter list, an empty list, a
   parameter-shaped parameter, and a swapped primary. The parser-side case
   parses the same function-signature partial declarations in both orders and
   compares the captured constructor and field facts, and its source regression
   shows that a different parameter list selects the primary.
   That evidence also exposed `sameStructure` comparing the packed
   member-specialization owner slot numerically, which hid cross-table owner
   identity; it now compares the primary and the owner structurally.
   The alias-pattern identity check reverses declaration and string insertion
   order and distinguishes different alias targets, arguments, and primaries.
   Member-alias owner resolution and concrete pack argument identity now have
   the same evidence: a second table resolves the alias and interns the pack
   elements in the opposite order, the two identities compare structurally, and
   paired negative controls reject the swapped owner/alias order and the
   permuted pack. A member-partial identity check now builds the same
   owner/non-type combinations in two tables with reversed declaration order and
   reversed string insertion, publishes each constructor, field, and
   member-function schema under that identity, and rejects the swapped owner and
   permuted non-type argument; `sameStructure` now compares typed and integral
   value arguments and integral-value payloads, which previously compared equal.
   The parser-side case parses the declarations in both orders, tears down the
   parser, and compares the captured constructor and field facts. Remaining
   identity coverage is tracked in [known issues](KNOWN_ISSUES.md).

Before declaring 3A complete, check every exit criterion in the plan and read its
[parallel architecture experiment](2026-08-24-parallel-front-end-architecture-experiment.md).
Boundary 3B (ABI-conforming mangling) and boundary 4 (authoritative expression
sema) follow 3A. Do not route around unfinished canonical-type ownership to start
them.

### Bounded unsupported cases

These seed adjacent slices; the authoritative inventory is
[known issues](KNOWN_ISSUES.md).

- Constraints: complex non-type concept argument expressions, constraints over
  packs or arrays, member/function dependent decorations, and forms that cannot
  be normalized leave candidates unordered. Constrained free-function templates,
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
  owner spellings rather than numeric `TemplateDeclId` suffixes.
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
  namespace/non-template-class targets. Single nontrivial type-pack expansions
  substitute the generic element expression per concrete element, and lockstep
  expansion substitutes every referenced pack when the effective binding contains
  all of them, including enclosing and local packs retained as separate binding groups.
  Callable member declarations normalize legacy return-type/pointer function-pointer
  arguments to canonical callable identity for partial-specialization deduction.
  Callable-pack, non-type-parameter/alias/trailing-requires member partials and
  other dependent owner/member arguments remain deferred. Nested classes inside
  selected member partials now retain and publish their method bodies through
  source aliases for both global and namespace-qualified owners. Declaration
  namespace resolution is centralized for class-owned template names.
- Non-null object pointer target identity, ambiguous/virtual-base member
  pointers, unpublished dependent bases, and the nested
  anonymous-union-in-anonymous-union hierarchy still need canonical subobject
  identity.

## Other open boundaries

- **Scratch rollback and publication:** `FrontendScratchTransaction` journals
  scratch state, candidate diagnostic records and note attachments in both the
  frontend and bound Parser engines,
  `DeclarationBuilder`, `TemplateDeclTable`, legacy type-registry
  rows and name/native bindings, index-keyed cold type payload stores, and
  pointer-keyed legacy `StructTypeInfo`/`EnumTypeInfo` arenas (unreachable ranges
  truncate; ranges referenced by a surviving row are retained), bound
  `SymbolTable` publication maps, pre-existing `TypeInfo` row snapshots,
  in-place global/namespace variable array type normalization, namespace
  metadata, the active Parser's cursor, append-only root publication, parse
  context stacks, class-template pack and lambda-capture stacks, pending explicit
  template arguments, current function/linkage, calling-convention state,
  pre-existing `QualifiedIdentifierNode` field rewrites, AST owner
  outer-template binding rewrites, and whole-declaration snapshots for
  pre-existing `StructDeclarationNode`, `FunctionDeclarationNode`, standalone
  `DeclarationNode`, `EnumDeclarationNode`, helper and template declarations,
  standalone/template variable declarations, friend declarations, and
  pre-existing `TypeSpecifierNode` shapes.
  Scope creation, cursor movement, and `ScopeRecord` publication roll back
  together after symbol-map undo. Nested commits stay
  provisional until the outer transaction commits; production speculative parsing
  is not yet integrated. The namespace and type-registry journals remain process-global;
  overlapping frontend transactions from different contexts are rejected, but
  ordinary writes from another context are not isolated. See
  [known issues](KNOWN_ISSUES.md).
- **Compiler bugs and bounded unsupported cases:** consult
  [known issues](KNOWN_ISSUES.md) before selecting adjacent work; add newly found
  bugs there.
- **Template-instantiation stack safety:** class-base preflight schedules plain
  nested-class member-type chains ending in a class-template-specialization alias
  (`tests/test_deep_nested_member_type_base_chain_ret0.cpp`); member-template
  segments and indirect alias targets remain open, and boundary 8A's AST-based
  instantiation and old-path deletion criteria are unfinished.
- **Callable ABI mangling:** MSVC and Itanium encode ordered callable wrappers
  and structured signatures, including function references and pointer returns.
  MSVC retains `tryMaterializeFlatCallableForMangling` for projectable shapes.
  Full ABI conformance remains boundary 3B; preserve calling-convention identity
  while completing that audit.
- **Pointer RTTI:** `typeid` carries the canonical pointer or member-pointer
  `TypeId` to the ELF and COFF writers. COFF descriptors coalesce across
  translation units. See the [RTTI plan](RTTI_IMPLEMENTATION_PLAN.md) and the
  remaining [reference binding](KNOWN_ISSUES.md#typeid-results-cannot-be-bound-to-a-type_info-reference)
  and [type publication](KNOWN_ISSUES.md#some-member-pointer-spellings-lose-type-identity-before-rtti-emission) gaps.
- **Boundary 4 handoff - member-function-pointer descriptor identity:** a
  concrete member-function-pointer descriptor now reconstructs without the
  compatibility projection. `canonicalizeType` stamps the published class
  identity onto the signature's structured return and parameter components
  (`bindPublishedClassComponents`), and `tryImportCanonicalTypeDesc` binds the
  owner spelling carried by the signature before importing, so
  `materializeTypeSpecifier` round-trips the member pointer. Remaining: dependent
  address NTTP cases still return `Unresolved`, and the identity stamp should
  move into the remaining signature writers so the centralized step can be
  dropped.
- **Partial-specialization identity handoff:** canonical pattern identity and
  pattern-schema keying are 3A work; `TemplateDeclId`-keyed registries,
  specialization and instantiation caches, and facade lookups are boundary 6;
  removing name-based partial-specialization replay and selection is boundary
  8A. Synthesized `$pattern` names are diagnostics only in all three.
- **Out-of-line member function template identity:** a definition with a
  resolved class-template pattern owner adopts the in-class `TemplateDeclId`
  when the member name, template parameter shape, signature, and constraints
  match, including an equivalent trailing `requires`-clause. The definition
  stamps references to its own type parameters with that ID and position.
  A three-head definition such as `Owner<T>::Box<U>::f` keeps its final
  template head for redeclaration matching. Signature types from both class
  heads compare by declaring head and position, and body attachment uses the
  matched function declaration. Two-head definitions with a renamed class
  parameter also attach by declaration identity when their canonical signature
  types match positionally. Body replay binds the concrete arguments to the
  definition's enclosing and function parameter names by position. See the
  [unmerged cases](KNOWN_ISSUES.md#out-of-line-member-function-template-identity-has-unresolved-shapes).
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

A narrow-to-wide scalar assignment to a struct member now materializes the
converted value at the member's width before emitting the member store. Without
this, `Destination::wide = Source::small` stored only the low 16 bits of the
converted value and the backend later read uninitialized upper stack bits,
making `test_assignment_other_rvalue_keeps_implicit_move_ret0.cpp` fail
intermittently under Linux no-PIE. The deterministic regression is
`tests/test_member_wide_assignment_narrow_source_ret0.cpp`.

Retain the native end-to-end pointer-to-reference diagnostic guard: parenthesized,
chained, and nested reference aliases must report #1001 at the pointer token;
valid function-returning-reference declarators must still parse.

After canonical identity changes, run
`python tests/architecture/run_canonical_types.py --mutations`; update changed
anchors while preserving each mutation's required rejection.

Run the host-native migration-counter and identity-inventory scripts under
`tests/migration_counters/` after compiler changes and keep every fixed-corpus
entry within baseline. A full `run_all_tests.ps1` run also executes the
flat-projection reader inventory (`tests/architecture/run_flat_projection_reader.py`);
focused runs skip it, so a source change that adds a reader is caught by a full run
and by CI's separate gate step, not by a single-file iteration. The gate counts the
alias accessors as well as the direct field reads, so a guard written with
`is_pointer()`/`is_array()` raises a file's count even when it replaces logic that
was already flat. The baseline is shared by the Windows and Linux jobs and
the ratchet only rejects values above it, so an entry whose count differs per
platform records the higher measured value: lowering it to a Windows-only
measurement makes the Linux job fail even though nothing regressed. A new counter
has four registration surfaces, and missing any one of them fails a platform rather
than a test: the print in `MigrationStats.h`, the PowerShell mapping in
`tests/runner/RunnerCommon.ps1`, the bash mapping in `tests/runner/runner_common.sh`,
and the sample telemetry strings in both runner self-test scripts. A parser resolves
no counter at all when a single mapped name is absent, so the failure appears as
every corpus entry being unmeasurable rather than as one missing counter.
`canonical_structural_trait_fallback` is 0 on the
structural-trait and lazy-constraint regressions; residual lazy-constraint
fallbacks are the constructibility probes, which need the canonical
constructor-query path.
Constraint evaluation keeps `TypeTraitExprNode` atoms on the canonical trait
evaluator, because that path publishes the operand entity before canonical
import. The general constexpr `evaluate_type_trait` path still imports raw
syntax operands and can record canonical shape-gap, structural trait fallback,
and TypeIndex entity-recovery counters for traits evaluated outside constraint
atoms. Boundary 3A owns publishing trait operands in that shared evaluator;
boundary 7 owns consolidating comparison atoms so constraint evaluation does not
need a generic constexpr first pass. Do not route type-trait atoms back through
the generic probe without completing those steps.
Record emptiness now ignores
`[[no_unique_address]]` empty members, and destructibility walks deleted
subobject destructors, including non-trivial variant members of union-like
classes. Deleted, protected, and first-declaration-defaulted special members
now share one triviality definition between the canonical facts and the
compatibility classifier: a deleted destructor remains trivial for
copy/trivial/POD classification while destructibility still rejects it, and a
defaulted copy or move constructor no longer clears trivial-copyability.
Explicit member-object-pointer template arguments now
publish their declaring-class identity through an ordered declarator before
canonical trait import, including pointer- and array-wrapped pointees.
Published record facts now have direct regression coverage for the triviality,
standard-layout, POD, empty, destructor, virtual, deleted, and inaccessible
constructor families: `test_canonical_member_property_trait_families_ret0.cpp`,
`test_canonical_inaccessible_converting_constructor_ret0.cpp`, and the native
`Canonical record property facts publish trait families` /
`Canonical constructibility rejects inaccessible converting constructors` tests.
Member-property publication now keys per-member lifetime facts by owning TypeId
and declaration ordinal. Record publication derives nothrow destruction, trivial
destruction, and union implicit-destructor deletion from those facts, so the
publisher no longer rewalks the legacy subobject graph for represented members.
Trait evaluation consults the same facts before falling back, with
access-sensitive lifetime answers and access-insensitive trivial-destructor
answers. Coverage is in
`test_canonical_member_property_member_lifetime_ret0.cpp`,
`test_canonical_member_property_union_access_ret0.cpp`, the native
`Canonical record member properties publish lifetime facts` /
`Canonical union member properties delete inaccessible variant destructors`
tests, and the canonical architecture regression. Aggregate `TriviallyCopyable`,
`Trivial`, `Pod`, destructibility, nothrow destruction, and virtual-destructor
facts are now published with an `AggregateTraitFacts` completeness tag. Canonical
trait evaluation reads them directly; recursive and compatibility paths remain
fallbacks without the tag. Codegen triviality and nothrow-destructor consumers
and pseudo-destructor lowering now query the published aggregate facts first.
`test_canonical_aggregate_trait_facts_ret0.cpp` covers combined base,
template-member, and anonymous-union propagation. Default-construction
publication now consumes member and base facts and tags the result with
`AggregateDefaultConstructionFacts`. Default member initializers use canonical
initializer, resolved-constructor, and array-element facts; only unresolved schema
entries keep the recursive fallback.
`test_canonical_default_construction_facts_ret0.cpp` covers template members,
bases, references, deleted or throwing constructors, and nothrow/throwing default
member initializers. Reference members bound to temporaries in default or
constructor mem-initializers are rejected with `ReferenceMemberBindsTemporary`
when the constructor is lowered; source regressions cover both initializer forms.
Named-object bindings evaluate in an address context, so global and local lvalues
store the bound object's address rather than its value. Namespace-scope reference
objects are part of that boundary: their storage holds the referent's address,
including a member or array-element byte offset, and reference reads and writes
dereference it. Static pointer initializers carry a base symbol plus a byte
addend, so a decayed array element, an in-class static-member array, and a
pointer-valued aggregate member at any offset store the addressed subobject.
Out-of-line static data member definitions now attach to the in-class
declaration for scalar, array, nested-class, namespace-qualified, and
class-template forms, so a non-const static array member without an in-class
initializer reaches the same qualified storage and decay path as an inline
member. Concrete conflicting definitions fail closed with
`OutOfLineDefinitionMismatch`, and the class-template array form parses without
crashing.
Empty and standard-layout
publication now aggregate member and base facts for represented records, covering
no-unique-address empty members and cross-base ownership rules; the existing
record-property matrix and canonical empty/standard-layout regressions exercise
the path. The inline dollar-recovery inventory and canonical-adapter source corpus remain
within their supported/deferred baselines. The fixed adapter corpus remains 26
supported and zero deferred. Gate 0's Windows and ELF
multi-translation-unit checks remain required compatibility evidence. See the
plan for complete boundary-specific validation.

Constexpr aggregate lookup walks materialized base subobjects with an explicit
worklist and shares brace partitioning with runtime initialization. Brace
partitioning no longer calls conversion-planning/user-conversion lookup for
aggregates without a user-declared constructor, which removed the O(depth^2)
work on the 1,024-level deep aggregate base chain. The focused Windows run now
compiles [`test_constexpr_deep_aggregate_base_member_access_ret42.cpp`](../tests/deep/test_constexpr_deep_aggregate_base_member_access_ret42.cpp)
within the stock runner's 120-second limit and the compiled program returns 42.
Keep the 1,024-level case as the validation target. See the open
[qualified object](KNOWN_ISSUES.md#constexpr-member-access-requires-an-unqualified-object-spelling)
and [reference argument](KNOWN_ISSUES.md#constexpr-aggregate-reference-parameters-lose-namespace-scope-arguments) cases.

For recursive-path changes, report the largest changed native stack frame and
whether stack use stays bounded as logical depth grows; do not raise the stack
limit to make a regression pass. Canonical traversal is iterative where noted,
but surrounding parser/substitution/lowering paths still recurse and do not
establish bounded native stack use for the whole template pipeline. Retain the
1 MiB native callable and canonical worklist guards, the 128-level alias limit,
and the 4,096-level import/trace guards. Current measured sizes to preserve:
`StructMember` is 320 bytes and `TypeSpecifierNode` is 600 bytes on the measured
Windows x64 build.

### Linux member-type CI continuation

The Linux pointer-reference overload failure exposed an Itanium mangling
collision: the legacy encoder emitted pointer constructors before references and
discarded referent pointer CV as if it were a by-value parameter qualifier. It now
emits outer constructors first, traverses legacy pointer levels from outermost to
innermost, and retains CV through references. Ordered and legacy encoders share
the ABI qualifier ordering. Native exact-encoding checks include 4,096 pointer
levels in both representations under the normal test stack.

The callable-array regression exposed a missing aggregate arithmetic conversion.
`Holder<long long>{int_value}` tagged the source as a 64-bit member store while
leaving its producer 32-bit. Shared nested, array-member, default-member, and
synthesized default-constructor stores now use the existing numeric conversion
helper. The local aggregate store boundary still needs migration, as documented
in `KNOWN_ISSUES.md`; nested aggregate and contextual-bool gaps are recorded there
too.

### Null data-member-pointer representation boundary

The null data-member-pointer object representation is one shared ABI constant
(`kNullMemberObjectPointerRepresentation`, all bits one) owned by `IrType.h`.
Every direct producer the front end lowers uses it: declaration and
value-initialization, `static_cast`/`reinterpret_cast`, assignment, return,
argument passing, and conditional operands. Equality and inequality read the
same representation over the full 64-bit value, bool conversion zero-tests
against it, and base-to-derived member-pointer adjustment preserves it. A
data-member pointer designating the offset-zero member compares unequal to
null after direct initialization. Functional casts through a member-function
pointer alias also publish the alias's class owner for canonical identity. See
the remaining [offset-zero alias-cast](KNOWN_ISSUES.md#offset-zero-data-member-pointer-alias-casts-fold-to-the-null-sentinel)
and [static aggregate zero-fill](KNOWN_ISSUES.md#static-storage-aggregate-members-of-data-member-pointer-type-zero-fill-to-a-null-offset) gaps.

The `.*`/`->*` right-operand check lives in sema normalisation and reports
`InvalidDataMemberPointerOperand` at the operator before IR conversion.
Conclusive non-member-pointer operand types are rejected; dependent forms and
plain-pointer locals whose member identity was lost during dependent
substitution are deferred, as recorded in `KNOWN_ISSUES.md`.
