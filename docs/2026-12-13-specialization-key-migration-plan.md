# Class-template specialization key migration plan (boundary 3B, item 5)

This is the implementation plan for
[MIGRATION_PROGRESS.md](MIGRATION_PROGRESS.md#class-template-value-checklist)
item 5. It records the audit result and the ordered work. Compiler sources are
changed only after this list is written.

## Pointer arguments in the instantiation cache

- [x] Check request keys against independently composed pointer types and exercise repeated lookup.
- [x] Preserve pointer layers when composing nested specialization arguments from published identity.
- [x] Admit plain pointer projections and reject inconsistent annotations and unsupported declarators.

## Authoritative instantiation cache

- [x] Exercise a conflicting flat entry, a missing canonical entry and reversed namespace order.
- [x] Route reads and writes through one cache choice, including exact specializations and normalized arguments.
- [x] Validate generated-name candidates before reuse, aliasing or upgrading a layout.
- [x] Preserve the resolved type through lookup and cover the routing policy with architecture checks.

## Semantic identity contract

One specialization of one declared primary template is identified by:

- the published `TemplateDeclId` of the resolved primary (never a `StringHandle`,
  a generated `$hash` name, an AST address, or a type-table slot);
- the canonical converted arguments, in declared order, as interned
  `CanonicalTemplateArgument` links: `Value` for a value bound against the
  resolved primary parameter, `Type` for a canonical `TypeId`, `NonType` for a
  still-dependent source `ExprId`, and `Template`/`DependentTemplate` for
  published template declarations;
- the enclosing specialization `TypeId` for a member specialization, packed
  outside the member argument list.

`CanonicalTypeTable::templateSpecialization` /
`memberTemplateSpecialization` interns that tuple by structural content, so one
`TypeId` is the equality, hash and cache-key authority inside a frontend
context. `CanonicalValueBinding::generation_` is lifetime validation only and
never enters a key, a hash, or an ABI name. Unbound, deferred, or unconvertible
arguments do not produce a concrete `Value` identity.

## Audit result

Two identity worlds coexist:

- **Projection keys.** `SpecializationKey` (`TemplateRegistry_Pattern.h:1940`),
  `TemplateInstantiationKey` (`TemplateTypes.h:1071`) and `TemplateDeclTable::Key`
  (`TemplateDeclTable.h:361`) use `StringHandle` spelling,
  `TypeIndexArg`/`NonTypeValueIdentity` projections, and AST-address fragments.
  The former `InstantiationKey` and its process-global queue are now deleted;
  unkeyable cycle state uses a context-owned flat-key set. These projection keys
  have no `TemplateDeclId` and no owner.
- **Canonical keys.** `CanonicalTypeTable` interns
  `templateSpecialization(TemplateDeclId, CanonicalTemplateArgument[])` and
  `memberTemplateSpecialization(..., owner)` by structural node equality and
  `NodeHash`; `CanonicalTypeIdentityShape` provides a publication-independent
  shape comparison. `tryBuildCanonicalTemplateSpecializationKey`
  (`ParserTemplateClassShared.h:369`) is the only production producer today
  (`SemanticAnalysis.cpp:14103`).

Concrete disagreements:

1. `tryBuildCanonicalTemplateSpecializationKey` reads
   `argument.valueIdentity()` directly; for an integral value that is the raw
   `int64_t` plus `TypeIndex`, not the value converted against the resolved
   parameter. The published `class_value_binding` is ignored.
2. The class base-instantiation worklist cache
   (`Parser_Templates_Inst_ClassTemplate.cpp:490-716`) builds its own
   `BaseInstantiationArgumentIdentity`: integral values from `valueIdentity()`
   and a raw `int64_t`, and template-template arguments by spelling lookup in
   `gTemplateRegistry`. It hashes and compares that projection instead of the
   canonical specialization key.
3. Exact specialization lookup (`TemplateRegistry_Registry.h:913`) strips
   top-level cv as a compatibility projection, so `T` and `const T` can reach
   the same AST node even when canonical identity distinguishes them.
4. Partial-specialization selection (`TemplateRegistry_Registry.h:1042`) still
   matches through `TemplateTypeArg::operator==` bindings.
5. Generated `template_name$hash` names (`TemplateTypes.h:1216`) are parsed back
   into a template name by suffix stripping
   (`Parser_Templates_Inst_ClassTemplate.cpp:6420`).
6. Lazy member keys embed declaration AST addresses
   (`TemplateRegistry_Lazy.h:23`) and COFF function-template heads still encode
   `TemplateTypeArg` projections (`NameMangling.h:5003`).
7. Three canonicalizers disagree: exact specialization alias resolution
   (`TemplateRegistry_Registry.h:1373`), instantiation-key normalization
   (`TemplateRegistry_Types.h:1191`), and `TemplateTypeArg::operator==`
   (`TemplateRegistry_Types.h:578`). Matching adds compatibilities (top-level
   cv fallback at `TemplateRegistry_Registry.h:930`, Bool/Int at
   `TemplateRegistry_Pattern.h:1496`) that key equality cannot reproduce.
8. `gTemplateRegistry` specialization and instantiation caches have no
   transaction/rollback hooks, so speculative selection leaves committed state
   behind when a surrounding `FrontendScratchTransaction` rolls back.

## Todo

### Regressions first

- [x] Add a native unit regression that builds the same specialization through
      a converted and a forwarded argument and checks one canonical `TypeId`.
      Cover integer zero versus typed null pointer, two distinct same-named
      targets, owner distinction, and declaration distinction. Assert distinct
      `TypeId`s where identity must differ. Defaulted and constant-expression
      equivalence is covered by the existing suite and the end-to-end tests.
- [x] Add rollback, context-isolation and generation checks: a binding from a
      different table is rejected, a speculative key construction rolls back,
      and a retried construction reuses the earlier `TypeId`.
- [x] Add `_ret0` end-to-end tests for equivalent converted/forwarded arguments
      in both orders and for member-template identity across enclosing
      specializations. Existing registrations cover named/anonymous namespaces
      and explicit/partial specializations.
- [x] Extend the Itanium shell corpus and add a COFF `abi_coff` corpus with
      converted-equivalent arguments and distinct pointer/function targets,
      pinned against Clang.
- [x] Add mutation guards that reject restoring `valueIdentity()` in the key
      producer or spelling-based argument lookup in the instantiation cache,
      and mutations that drop the declaration, value type or owner from a
      canonical specialization key.

### Implementation

- [x] Add one canonical class-specialization key producer that accepts the
      resolved primary, its parameters, the argument list and an optional
      owner; import values through the published binding
      (`tryImportClassScalarValue`), types through canonical import, template
      arguments through published `TemplateDeclId`, and preserve dependent
      source `ExprId` as `NonType`. Fail closed for unsupported shapes; never
      substitute an unbound projection for a converted value.
- [x] Route the semantic-analysis specialization key through that producer and
      pass the resolved primary parameters at its call site.
- [x] Replace the base-instantiation worklist cache projection with the
      canonical specialization `TypeId` for equality and hashing, keeping the
      enclosing request identity structural so nested instantiation stays
      cycle-safe.
- [x] Normalize forwarded integral arguments to the resolved primary's declared
      destination before exact-specialization lookup, cycle keys and cache
      keys, so matching and cache-key identity agree with binding.
- [x] Gate exact-specialization and partial-specialization selection results on
      a canonical identity when both request and declaration publish one. The
      request side publishes one, both class-template selection sites reject a
      flat match whose declaration identity disagrees, a partial pattern is
      gated on its published primary, and a rejected flat match is replaced by
      a context-owned identity-keyed lookup. The process-global registry keeps
      its flat `SpecializationKey`; the context-owned replacement stays outside
      it so no context-local `TypeId` leaks into process-global state. Remaining
      boundary-6 cache work is in [KNOWN_ISSUES](../KNOWN_ISSUES.md).
- [x] Prove equality/hash/cache agreement with the unit and architecture
      regressions; equality was not migrated without the matching hash and
      cache-key change.

### Identity-keyed replacement slice (implemented, item not yet complete)

The gate is a caller-side validation because the process-global registry cannot
hold a context-local `TypeId`. `canonicalSpecializationSelectionAllowed`
compares two `TypeId`s interned in the current context; the context-owned
wrappers recompute the request key from the resolved primary and its converted
arguments and import the selected declaration's published specialization. A
side that cannot publish keeps the flat registry key authoritative, matching
the "when both publish one" contract. Owner shapes are compared separately so
a member declaration is not gated against a request that could not publish its
owner. Partial selection is gated on the pattern's published primary
`TemplateDeclId`. No spelling, `$hash` name, AST address, or flat projection is
used by the gate.

Mutations that make the gate unconditional are rejected by the architecture
harness. The `_ret0` regression covers distinct cv-qualified arguments,
converted/forwarded equivalence, pointer and struct arguments, and partial
patterns. The defaulted-NTTP selector regression was reduced to a conforming
form because `Trait<const T>` no longer reuses `Trait<T>` through the exact cv
fallback. The partial gate now recovers a source partial's primary from its
published class-partial environment rather than the injected class pattern,
which only instantiated nodes carry; the partial environment is stamped from
the namespace-resolved primary at declaration time.

A gated-out flat match now gets a second lookup in `ContextSpecializationRegistry`,
owned by `FrontendContext` and keyed by the same canonical specialization `TypeId`
the request side interns from the published primary `TemplateDeclId` and its
converted argument links. Exact specializations are published there at registration
from the namespace-resolved primary. The registry has journaled rollback and is
reclaimed with the context; it never stores a spelling, a generated `$hash` name,
an AST address, a flattened `TypeIndex`, or a context-local `TypeId` in
process-global state. The request key also fails closed when a concrete value has
no published binding, matching the declaration side. Native unit tests cover
namespace-distinct primaries, owner distinction, converted/forwarded equivalence,
rollback, and context isolation; the `_ret0` regression covers the same source
shapes. Architecture guards reject spelling, projection, and `$hash` keys in the
new lookup and registry code.

Concrete, fixed-arity requests with supported declarators and no templated
owner use the canonical specialization TypeId exclusively when available.
Generated-name candidates must agree with the cached result or independently
publish the same identity. The registry journals a
declaration or instantiation only while a transaction is open, and marks carry
both a nesting depth and a monotonically increasing generation, so ordinary
parsing does not grow the journal and a stale mark from a committed outermost
transaction cannot be reused at the same depth. The two full-specialization
publication sites share one helper and `TemplateDeclTable` reverse lookups use
an id-to-key index. Native mutation builds exercise the wrapper's owner-shape
decision, and end-to-end regressions cover plain-versus-member shapes, two
member specializations under one owner, partials under different primaries, and
reversed use order with mixed native widths, structs and templates.

The declaration-registry key builder now imports a template type argument's
full `pointer_depth` with each level's cv from `pointer_cv_qualifiers`, using
`None` for unannotated levels. Resolved alias arguments can carry pointer levels
without a matching cv annotation; rebuilding from the cv list alone collapsed
`identity<int*>` onto `identity<int>` before any cache was consulted. A native
regression builds keys from such arguments and publishes them through the
declaration registry, so the two shapes must stay distinct. The structural
guard on the instantiation cache stays conservative: pointer, reference, array,
cv, member-pointer, ordered-declarator and callable arguments still prefer the
flat compatibility path until each import is independently validated.

Shallow validation applies the enclosing argument's declarator to the completed child specialization, keeping `Box<Leaf<T>*>` distinct from `Box<Leaf<T>>`. Extra pointer cv annotations without a pointer level are unsupported and fail closed.

The declaration registry and instantiation cache now use exact type import for base cv, pointer levels and references; each pointer level uses its own cv, defaulting to unqualified when an alias omits it.

### Context-owned cycle state and identity-first lookup (implemented, item not yet complete)

`ContextSpecializationRegistry` carries an in-flight set keyed by
the same canonical `TypeId` value as its declaration and instantiation maps,
with journaled previous membership so speculative entry and exit roll back with
the frontend transaction. `try_instantiate_class_template_body` wraps keyable
requests in a context-owned guard; unkeyable requests use the journaled flat-key
set in the same context (the former process-global `InstantiationQueue` and its
flat key are now deleted). Completion is the context-owned
instantiation entry, whose read already precedes the flat key, and a canonical
miss is now authoritative: the flat `instantiations_` entry is not consulted for
a keyable request. Exact specialization lookup also consults the context-owned
identity registry before `specializations_`, so a spelling/TypeIndex entry
cannot override a declaration published under the resolved primary and
converted arguments.

Native regressions cover distinct primaries, mixed native argument widths,
member owners, re-entry, end, rollback, nested transactions, committed prefixes
and separate registries. Two behavioral mutation builds now reject an
unconditional rejection of a side that cannot publish identity, covering the
native decisions the AST-dependent parser wrappers delegate to. The wrappers
themselves keep textual guards because they need AST nodes and cannot be linked
into the native harness.

The new `_ret0` regression varies the argument shape across same-named
namespaces. A same spelling with identical arguments still collides in the
generated `$hash` type-map name before identity is consulted, so that shape
cannot yet prove at source level that removing the canonical cache changes the
result; see the documentation note below.

### Flat mirror write retirement (implemented, item not yet complete)

Keyable requests now have one record. The two class commit sites and
`instantiate_full_specialization` already route instantiation completion through
`ClassInstantiationCache::publish`, which writes only the context-owned
instantiation map when a canonical key exists; the extra `unfilled_cache_key`
mirror is used only for requests that cannot publish identity. Those requests
now keep their cycle marker in the context-owned flat-key set rather than a
process-global queue. This slice closes the exact-specialization
side: `publishExactClassSpecializationIdentity` now reports whether it published
a canonical declaration, and `registerExactClassSpecializationWithIdentity`
writes the flat `SpecializationKey` only when that publication fails. A
forward declaration and its full definition share the same step, so neither can
leave a spelling/argument mirror that outranks the context-owned declaration.
The publication itself is journaled with rollback and nested-commit semantics,
so a speculative declaration withdrawn from the context no longer leaves a
process-global entry behind.

`tests/architecture/specialization_mirror_write_inventory.tsv` inventories every
remaining flat write site with a boundary-6 removal target; the source check
rejects a new or growing site and a removed site must be removed from the
inventory. Native publication/rollback and namespace/argument-width regressions
cover the context-owned authority. `$hash`/`$pattern` names still collide when
two distinct specializations share an unqualified spelling and arguments; see
[KNOWN_ISSUES](../KNOWN_ISSUES.md). Item 5 stays unchecked until the flat
readers and generated names migrate.

### Concrete-base inherited-member identity (implemented, item not yet complete)

The earlier `StructTypeInfo::base_classes` branch of the use-time owner fallback
read the unqualified base spelling (`base_spec.name` and the base row's
unqualified `baseTemplateName`) and used `gTemplateRegistry.lookupTemplate` as
the deciding lookup for an inherited member template. Same-named bases in
different namespaces therefore selected one shared `Base::Inner` member. That
branch is retired. For an already-instantiated owner, each concrete base
specialization now publishes its primary `TemplateDeclId`; the shared helper
`publishedInheritedMemberClassTemplate` maps that published primary to the
enclosing `OwnerId` and finds the member primary's `TemplateDeclId` inside that
owner, and the caller validates the published pattern before using it. No
unqualified base spelling, generated `$hash` label, AST address or flattened
`TypeIndex` is a deciding key; a base with no published primary fails closed.
The member name stays an interned lookup key within the published owner, not a
global identity. Generated names remain non-authoritative labels only.

Native regressions cover same-named base families under distinct namespace
owners, distinct mixed-width/struct/pointer member specializations, reversed
publication order, an unstamped base that fails closed, transaction rollback and
separate tables. The `_ret0` regression covers the observable behavior across
same-named namespaces, mixed native widths, a struct, a pointer, a dependent
owner and reversed declaration/use order. An architecture guard rejects any
reintroduction of a spelling or `$hash` deciding lookup in that branch, an
inventory ratchets the spelling-lookup count at zero, and a behavioral mutation
that fabricates a global owner is rejected by the native regression. The guard
and the mutation were each verified to fail on their own bypass.

### Remaining work explicitly out of this slice

- Retire the remaining flat process-global storage for
  `TemplateRegistry::specializations_` / `instantiations_` (boundary 6). Context-owned
  identity now precedes both maps and is authoritative for keyable requests;
  keyable requests no longer write either flat mirror, and the process-global
  `InstantiationQueue` compatibility path has been deleted. Cycle state for
  requests that cannot publish identity (unresolved primaries, packs, dependent
  arguments, template-owned names, unbound concrete values, structurally modified
  declarators and omitted default arguments) is now a journaled flat-key in-flight
  set inside `ContextSpecializationRegistry`, with native rollback/isolation
  coverage and behavioral mutations; no spelling or flat `TypeIndex` projection
  reaches process-global state. The maps still HOLD the compatibility entries
  written for those unkeyable shapes. Spelling-only readers already resolve the
  declared primary and rebuild the context-owned key through
  `lookupExactClassSpecializationForReader` before using that compatibility
  fallback, but a reader with no resolvable primary still needs the flat
  projection. Deleting the maps needs those remaining projections, the
  unqualified stem and the generated names to stop being the deciding lookup
  key. The type-argument projection now preserves pointer depth, and the
  declaration registry keys on that faithful import; the instantiation cache still fails
  closed for structurally modified declarators rather than trusting an
  unvalidated import. These maps cannot hold a context-local canonical `TypeId`
  without breaking frontend isolation. `tests/architecture/flat_template_storage_inventory.tsv`
  ratchets every remaining read or write with a `boundary6-specialization-identity`
  removal target.
- The reversed-order instantiation-cache source regression now publishes the
  second same-spelled primary only after the first request. Removing the
  canonical cache lookup still does not make it fail: the flat stem is
  disambiguated once both primaries are visible, and generated `$hash` names can
  reuse an earlier type before the cache is consulted. The generated-name
  type-map collision for identical spelling and arguments is now closed on the
  full-specialization declaration path (qualified label derived from the
  resolved primary when a same-name conflict exists), and
  `test_specialization_generated_name_namespace_collision_ret0.cpp` is the
  load-bearing reversed-order regression with a recorded non-vacuity contract.
  The cache itself is covered by native tests with distinct primary ids; a
  source-level regression that isolates the instantiation cache alone remains
  open.
- Retire `$hash` name generation and suffix stripping on the remaining paths,
  the name-keyed partial pattern fallback, AST-address lazy-member keys, and the
  remaining flat-projection readers (item 6 and boundaries 6/8A). The
  full-specialization declaration label is namespace-disambiguated and the
  member-owned label keeps the concrete specialization owner; both stay
  non-authoritative labels, not identity. The member-owned path's non-vacuity
  was verified by a temporary bypass that removed only its concrete-owner early
  return: `Outer<2>::Inner<int>::tag` collapsed to the `Outer<1>` value and the
  regression failed. Use-time generated-name validation no longer strips
  `$hash`: every `TypeInfo::setTemplateInstantiationInfo` stamp site passes its
  resolved primary explicitly, so a dependent or in-flight class-template owner
  publishes its primary `TemplateDeclId` on the row and the fallback recovers
  the declared primary pattern from that id before walking its deferred bases.
  The inherited base name is qualified with the deferred base's published
  definition namespace, so same-named owners in different namespaces keep
  distinct inherited member rows. An owner with no published primary fails
  closed and an architecture guard enumerates all stamp sites to reject a row
  stamped without an explicit primary.
  `test_dependent_owner_inherited_member_identity_ret0.cpp` records the
  load-bearing shape: before the fix its three namespace owners all resolved to
  the first namespace's member value.
  `test_dependent_owner_stamp_coverage_ret0.cpp` covers a partial-specialization
  stamp site. Native regressions cover the published field and its legacy-journal
  rollback; an architecture mutation that drops the published primary and guard
  bypasses keep the decision on identity. The
  dependent owner's arguments remain dependent and cannot compose concrete
  canonical values, so only the primary is published; that is the documented
  fail-closed decision for the owner-argument component. The `TypeInfo` stamp
  uses the process-global legacy journal, which remains a boundary-6 handoff.
  The earlier `StructTypeInfo::base_classes` spelling branch has since been
  retired (see
  [Concrete-base inherited-member identity](#concrete-base-inherited-member-identity-implemented-item-not-yet-complete))
  and is no longer a handoff. Partial `$pattern` records, AST-address
  lazy-member keys and the remaining flat projections still need migration. The
  environment-keyed partial record is guarded as authoritative, but the
  documented name fallback (unnormalizable constraint identities) is
  deliberately left for constraint normalization or boundary-8A replay;
  fail-closing it broke 27 tests.
- Migrate legacy Itanium/COFF function-template argument encoders and the
  `CanonicalIdentityCompare` shape fallback where canonical import is still
  unavailable.
- Mark item 5 complete only after these exit criteria are satisfied.

## Validation

Build with `.\build_flashcpp.bat` and the WSL clang modular build. Run focused
regressions while iterating and leave the full suite to CI. Run
`python tests/architecture/run_canonical_types.py --mutations` and the
migration-counter scripts after compiler changes; update anchors only while
preserving each mutation's rejection.
