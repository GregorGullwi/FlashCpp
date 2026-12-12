# Front-end migration progress

This is the handoff for agents continuing the migration. The
[rearchitecture plan](2026-08-24-front-end-rearchitecture-plan.md) is
authoritative for the design, boundaries, and exit criteria. This file records
the current boundary state, supported coverage, and validation contract;
per-commit history belongs in git and the regression suite. Unresolved gaps are documented
only in [KNOWN_ISSUES](KNOWN_ISSUES.md); link there instead of restating them.

## Next boundary: 3B ABI gaps (Gate 1 still open)

Boundary 3A is complete; 3B now has canonical COFF and Itanium callables,
specializations, constructor/destructor, assignment, and constructor-template owners.
Class-template constructors and assignments share one canonical Itanium owner path,
with shallow argument composition for deep chains. COFF function-template ids encode published
primaries plus canonical arguments as `??$Name@Args@` with back-references.
Gate 1 still tracks the
[remaining ABI compatibility paths](KNOWN_ISSUES.md#remaining-boundary-3b-mangling-paths).
Boundary 4 semantic-result bridges are landing iteratively and must consume
published result slots. Mangled names must stay
byte-for-byte clang/MSVC on the pinned corpora and parse-order independent.

Conversion planning now consumes the source value category published on
`SemanticExprInfo`; type-level callers without an expression node pass an explicit
category after peeling the legacy marker, and no marker stripping remains in the
planner body. `getExpressionTypeQuery` returns the published expression type for
identifiers and literals without synthesizing a value-category reference marker;
value-category consumers apply sema's published category explicitly through
`ParserSemanticServices::getExpressionTypeWithCategory` and
`getForwardingDeductionType`. All `*FromLowering` query bridges are deleted;
AST-to-IR, parser, constexpr, and templates use the same semantic queries except
for explicitly documented parser-local paths for unpublished constexpr operands
and template deduction.

Boundary 4 publishes semantic expression results through a pinned `ExprId`-keyed
arena in `FrontendContext`; the legacy pointer-keyed slot carries the ID as a
syntax-handle bridge. The arena is journaled in `FrontendScratchTransaction`, with
count-based rollback for records and binary-operation facts. Speculative
normalization outside that transaction is tracked in
[known issues](KNOWN_ISSUES.md#production-speculative-parsing-is-not-yet-integrated-with-frontend-scratch-transactions).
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

## Boundary 3B implemented coverage

Canonical COFF callable and class-template parameter encoders consume published
declarations, owners, and argument `TypeId`s. Function-template ids encode the
selected primary as `??$Name@Args@`, including explicit type specializations,
implicit free and member instantiations, expanded packs, integral-like values,
integral `auto` values, and `auto` values of type `decltype(nullptr)`. Free and
member operator templates use MSVC operator codes; conversion templates use
`?B` with the conversion target in the result type. Free-operator candidate
selection probes signatures before materializing the selected body.
Explicitly typed null member-pointer arguments use their canonical declared
type. Data-member pointers select `-1` or `0` from the owner's published
polymorphism and virtual-base facts; member-function pointers use `0`.

Concrete class-template specializations use canonical COFF owners for
constructors, destructors, and assignments. Virtual assignment definitions,
vtable entries, and secondary adjustor thunks use `??4`. Constructor templates
encode type and integral-like arguments, integral and nullptr `auto` values,
explicitly typed null member pointers, and a single deduced type or value pack.
Snapshot bindings preserve the pack's parameter kind and empty-pack marker
independently of enclosing class arguments.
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

Itanium class-template special members encode published `TemplateDeclId`s and
argument `TypeId`s, including assignment definitions and relocations. Free
function-template instantiations encode the selected primary's published
template-id: the flattened arguments are grouped by parameter, including a
mid-list or trailing pack. Type arguments use the canonical Itanium type
encoder for builtins, records, enums, arrays, pointers, references,
callable and member-pointer types, and namespace-scope or directly member-owned
class-template specializations. Multi-component names reuse the longest
substitution prefix they share with the enclosing symbol (`abi::nested::Owner`
inside `abi::nested::f` back-references `abi::nested` once), and an anonymous
namespace contributes the empty component the ABI spells `12_GLOBAL__N_1`; a
function whose name carries that component is emitted with local binding so two
translation units never share it. Non-type arguments encode integral, bool,
character (including `char8_t`, `char16_t`, `char32_t`, and `wchar_t`), enum,
nullptr, null object/function/member pointer, `auto`, `decltype(auto)`, and
dependent declaration literals. The literal type follows [temp.param]/6:
top-level cv on the parameter type is ignored while pointee cv is kept, so
`template<const int N>` encodes `Li4E`, `template<int* const P>` encodes
`LPi0E`, and `template<int* const* P>` encodes `LPKPi0E`. A parameter declared
on a type parameter keeps its pointer wrapper and substitutes the concrete
argument, so `template<class T, T* const* P>` spells `TnPKPT_LPKPi0E` while a
bare `template<class T, T V>` spells `TnT_`. Deduced parameters carry the
`<template-param-decl>` prefix clang emits (`TnDa`, `TnDc`, `TpTn...J...E`,
including empty packs). The dependent signature keeps template parameter
references symbolic (`T_`, `PT_`, `RT_`, `DpT_`) and shares one `S_`/`S<n>_`
substitution table with the template arguments. Deferred aliases publish
canonical materialized targets, and direct nested and member-pointer uses
redirect their imported owner to the complete target chain.

Itanium ordinary member function templates with type parameters use the
selected primary's `TemplateDeclId` to validate membership in the concrete
class layout. The class chain, member template prefix, template arguments,
and dependent signature share one substitution table. For example,
`Box<int>::mix<int>` in an anonymous namespace encodes the repeated member
type parameter as `T_` followed by `S3_`. The ABI corpus compares four
instantiations with Clang, varying the class argument, member argument, and
cv/ref qualifiers, and links the calls against their definitions.

Itanium member-function names encode the published owner chain instead of the
declaration node's owner spelling. A class-template specialization contributes
its primary `TemplateDeclId` and argument `TypeId`s, a plain or nested class
contributes its published record components, and an anonymous-namespace owner
contributes the empty component the ABI spells `12_GLOBAL__N_1`, so
`Box<int>::get` no longer uses a `$hash` owner and `VBase::~VBase` no longer
drops the component. A shape that fails the canonical gate keeps the
declaration spelling with its declaration namespace split off, so nested
classes retain their enclosing component and same-named nested classes in one
anonymous namespace keep distinct destructors. A translation-unit-local class
without virtual bases publishes only the base-object `C2`/`D2` special-member
variant clang emits, and those function symbols keep ELF local binding. The
anonymous-member corpus pins 25 defined `_Z` symbols with their binding letters
against clang, covering a plain class, a class-template specialization, a
nested anonymous namespace, a named namespace inside an anonymous one,
same-named nested classes, and a named-namespace control; a runtime regression
calls those members and a two-translation-unit case links two units' members so
the canonical definitions and their call relocations must produce the expected
result.

Itanium class-template owners encode direct, zero-offset addresses of
ordinary non-const arithmetic variables at namespace scope. The declaration
publisher records the variable form on the entity. Shallow owner composition
and full parameter import use the same canonical pointer value, and the
address expression uses the target entity's declaration namespace and name.
The ABI corpus compares constructors, assignment and getters with Clang
and distinguishes two same-named targets in different namespaces through
local member definitions and calls.

Direct function addresses in Itanium class-template arguments carry the
selected function's `EntityId` and canonical signature. For ordinary free
functions with no parameters or builtin parameters, the address expression
encodes the declaration namespace, name and bare parameter list. A unique
qualified function address retains its target through argument comparison,
hashing and direct callback invocation. The anonymous-member corpus compares
local symbols with Clang and exercises two callbacks with the same leaf name
and signature in different namespaces, plus a global zero-argument callback.

Direct member-pointer arguments of class templates use the canonical
declaring class and member ordinal for fields and ordinary unqualified
methods of namespace-scope records. The Itanium encoder checks the class
against the declared template parameter and the selected field type or
method signature against the published schema. Shallow constructor owners
and full class imports share that pointer value. The ABI corpus compares
local constructors and field readers plus named-namespace method readers
with Clang, then exercises two fields and two methods of the same class.

On the Itanium path, a nested class in an ordinary primary template
instantiation gets its own destructor declaration for an in-class definition,
including deferred bodies. The layout and the instantiated class share that
declaration, so definitions and automatic cleanup calls use the enclosing
specialization's canonical arguments. The ABI corpus checks distinct
`Outer<int>::Inner` and `Outer<long long>::Inner` destructors, named-namespace
`D1` and anonymous-namespace local `D2` symbols, and cleanup effects that
depend on the enclosing argument. The COFF control pins the existing name.

A nested class in a selected class-template partial specialization now owns the
same concrete destructor on the Itanium path. The specialization publishes its
declaration to the lazy nested-type entry, and the instantiated nested class
attaches that declaration as its owner so canonical names reach the selected
specialization's arguments. The destructor declaration, layout, lazy registry and
generated body share the concrete owner and its effective bindings. The ABI
corpus checks distinct `Outer<int*>::Inner` and `Outer<long long*>::Inner`
destructors in named and anonymous namespaces against clang, ELF local binding
for the anonymous case, cleanup bodies that use the deduced argument, and the
unchanged COFF spelling.

On the Itanium path, a nested constructor of a class-template instantiation now
uses the declaration namespace published on its instantiated record layout, not
only the owner `TypeInfo` namespace. An anonymous-namespace owner therefore
publishes the base-object `C2` instead of `C1` when it has no virtual bases,
matching clang's single-body omission for a translation-unit-local class. Named
owners keep the existing complete-object `C1`. The ABI corpus checks distinct
`Outer<int>::Inner` and `Outer<long long>::Inner` constructors in named and
anonymous namespaces against clang, ELF local binding and construction-call
relocations for the anonymous case, and construction effects that depend on the
enclosing argument. The COFF control pins the unchanged nested-constructor
spelling.

For Itanium RTTI and vtable type names, namespace-owned plain classes and nested
class chains are reconstructed from the published namespace handle and
declaration `EntityId` owner chain; namespace-owned class-template primaries use
their `TemplateDeclId`. This covers global, named, and nested anonymous
namespaces without inspecting a `TypeInfo` spelling. Class-template
specializations continue through the existing canonical `TemplateDeclId` and
`TypeId` owner encoder.

On ELF, vtables for plain classes and their nested classes in an anonymous
namespace use the namespace component and local binding, including classes in
named anonymous namespaces and same-named owner chains. Encodable class-template
specializations use their canonical primary and arguments for the vtable owner.
Canonical RTTI names that encode an anonymous namespace use local binding.
The ELF writer prefixes their stored name bytes with the libstdc++ non-unique
name marker `*`. The symbol spelling and public `type_info::name()` stay
unchanged. A libstdc++ consumer compares descriptors from two FlashCpp objects
for same-spelled anonymous classes, a derived class and a pointer, with a
shared external class as the equality control.

Private secondary vtables for anonymous-namespace owners also have local binding.
Itanium secondary table definitions and vptr relocations share a private name
formed from the complete and base primary vtable symbols and the subobject
offset. The ABI corpus checks two same-named hierarchies under distinct
namespace paths in one object and pins the existing COFF spelling separately.
Unqualified base identifiers use contextual lookup before the shared short
name alias. A layout regression gives same-named bases in sibling anonymous
namespace paths different sizes so an incorrect base selection changes the result.

ELF data definitions in anonymous namespaces use local binding from the
published namespace registry identity; static data members use their published
class owner's namespace identity. This covers nested anonymous namespaces,
named namespaces nested inside anonymous namespaces, and same-named static data
members under distinct owners. The ABI script checks matching anonymous data
names and binding against Clang 18, verifies that source spellings containing
`_GLOBAL__N_1` stay external, and relocatably links repeated anonymous data
definitions. It checks class static-member binding while leaving their
compatibility spellings unchanged. Synthetic reference temporaries, string
contents, member-function-pointer descriptors, and virtual-base dispatch tables
use local binding when their per-translation-unit identity requires it. The COFF
writer ignores the locality metadata, so this ELF change does not alter COFF
names or symbol storage classes; the existing COFF ABI script pins the
anonymous-data compatibility spellings.

The pinned corpus is checked against clang 18 spellings. Pinned COFF corpora
check byte-for-byte names against Clang/MSVC. Constructor
and operator-template coverage also checks call relocations; long-name coverage
checks final-symbol hashing across definitions, references, exports, and RTTI.
Gate 1 remains open on the
[active ABI gaps](KNOWN_ISSUES.md#remaining-boundary-3b-mangling-paths).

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
  - a failed `decltype` default-argument reparse rolls back through a frontend
    scratch transaction without changing committed registries;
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
  provisional until the outer transaction commits. The `decltype` default-argument
  reparse is integrated with frontend scratch transactions; other speculative
  paths remain. The namespace and type-registry journals remain
  process-global: overlapping frontend transactions from different contexts are
  rejected, but ordinary writes from another context are not isolated. See
  [known issues](KNOWN_ISSUES.md).
- **Compiler bugs and bounded unsupported cases:** consult
  [known issues](KNOWN_ISSUES.md) before selecting adjacent work; add newly found
  bugs there.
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
  deletion diagnosis. Sema suppresses an implicit twin only when a deleted
  declaration has the same referent shape, and constructor-call, initializer-list,
  and codegen selections consume the selected declaration's published facts with
  the initializer's real cv-qualification. See the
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
- **Callable ABI mangling:** Itanium and x64 MSVC function signatures use
  canonical `TypeId`s for migrated callables, member pointers, and namespace-scope
  and member-owned class-template specializations. Plain-class owners and
  aliases to member-owned specializations share the owner reconstruction; plain
  class special members also use canonical owners. Itanium tracks substitutions. MSVC tracks name and parameter back-references
  in the symbol and in each template-id. The pinned Windows corpus checks COFF
  symbol bytes against Clang. A multi-translation-unit test reverses the order
  of specialization publication before linking the same signature. See
  [remaining ABI work](KNOWN_ISSUES.md#remaining-boundary-3b-mangling-paths).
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
