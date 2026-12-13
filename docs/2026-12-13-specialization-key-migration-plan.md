# Class-template specialization key migration plan (boundary 3B, item 5)

This is the implementation plan for
[MIGRATION_PROGRESS.md](MIGRATION_PROGRESS.md#class-template-value-checklist)
item 5. It records the audit result and the ordered work. Compiler sources are
changed only after this list is written.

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
  `TemplateInstantiationKey` (`TemplateTypes.h:1071`), `InstantiationKey`
  (`InstantiationQueue.h:39`) and `TemplateDeclTable::Key` (`TemplateDeclTable.h:361`)
  use `StringHandle` spelling, `TypeIndexArg`/`NonTypeValueIdentity` projections,
  and AST-address fragments. They have no `TemplateDeclId` and no owner.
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
- [ ] Gate exact-specialization and partial-specialization selection results on
      a canonical identity when both request and declaration publish one. The
      request side now publishes one; the global registry still stores and
      compares the flat `SpecializationKey` and needs a context-owned
      `TemplateDeclId` key (boundary 6). Remaining gaps are in
      [KNOWN_ISSUES](../KNOWN_ISSUES.md).
- [x] Prove equality/hash/cache agreement with the unit and architecture
      regressions; equality was not migrated without the matching hash and
      cache-key change.

### Remaining work explicitly out of this slice

- Key `TemplateRegistry::specializations_` / `instantiations_`,
  `InstantiationQueue`, and `TemplateDeclTable` by `TemplateDeclId` in a
  context-owned registry (boundary 6). These are process-global and cannot hold
  a context-local canonical `TypeId` without breaking frontend isolation.
- Retire `$hash` name generation and suffix stripping, the name-keyed partial
  pattern fallback, AST-address lazy-member keys, and the remaining
  flat-projection readers (item 6 and boundaries 6/8A).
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
