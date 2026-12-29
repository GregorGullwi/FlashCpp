# Known Issues

This file is the authoritative inventory of unresolved gaps. Describe only the
remaining behavior and the next required change; completed work belongs in
`MIGRATION_PROGRESS.md`, which should link here instead of restating issue
details.

## AST-to-IR still resolves namespace-scope names by spelling

`IdentifierNode::resolved_name` is populated for static members and static
locals, but not for ordinary namespace-scope variables or functions. IR lowering
therefore re-runs unqualified lookup through `current_namespace_stack_`, and
detached static-storage initializer evaluation reconstructs a namespace context
from that stack. The Boundary 5 fix is to publish the resolved
declaration/entity identity on the identifier in sema, consume it in
AST-to-IR, and delete the IR lookup paths. Until then the IR namespace context is
a transitional bridge, not a second semantic authority.

## Operator candidate lookup still lacks complete member-name provenance

Hiding sets for forms that a requires-expression evaluates before class rebinding
remain unsupported; forcing that evaluation ordering overlaps Boundary 8A
class-template instantiation.

## Remaining dependent member-template field forms need concrete TypeInfo

Alias/non-type partial patterns still need grouped substitution and complete
canonical publication. Keep those unsupported fields fail-closed; the lockstep
follow-up entry below records the remaining paths.

## Remaining structural NTTP shapes need canonical value import

An explicitly empty list for a nested anonymous union can initialize its first
variant even when a later variant has a default member initializer. Apply the
default-member selection rule at the union boundary represented by the empty list.

Long double structural values are explicitly deferred until the backend gains
real long-double support. Do not extend structural identity carriers for a type
whose representation collapses to double elsewhere; keep these cases fail-closed
and track them with the broader long-double workstream.

Non-null object/function pointer targets, ambiguous or virtual-base member
pointers, and non-null object/function pointer array elements still need
declaration identity in their live constexpr payloads. Selected non-null function
target identity must survive evaluation, structural serialization/rehydration,
equality/hash, and template argument binding. Do not recover target identity from
a spelling or ABI symbol.

Object pointer arguments publish a target when the address-of operand is a bare
identifier, a namespace-qualified variable, a static data member of a
non-template class, or an element of a named array. A static member of a
class-template instance and a data-member address still lose identity, so two
distinct objects can instantiate the same specialization. The class-owned forms are not in the qualified
scope's symbol table; the class member list owns them, and publishing one needs the
class's declaration-builder entity as its owner. A non-template class declaration
provides that entity, but an instantiated class has no declaration node, so its
members have no owner to publish under until template instances carry one. That needs
boundary 6: the declaration builder keys a
class entity by owner, name and a signature that is always zero for classes, and an
`OwnerId` has no payload for a structural argument identity, so distinguishing two
instances of one template needs the structural-keyed registry work
`TemplateDeclId`-keyed owners belong to. Do not distinguish instances by spelling.
A function pointer member whose target returns a non-void type loses its identity
before the structural value exists: `constexpr Key key{&function, 1}` with an
`int (*)()` member records an integer zero instead of the function target, while a
`void (*)()` member keeps its published target and signature. Two such values
therefore compare equal as template arguments, and two distinct functions collapse
into the same one. This is producer-side, in the constexpr evaluation of a
non-void function address-of; canonical import cannot recover the target and must
not guess one from a name.

A member whose pointer has no publishable target makes structural extraction fail.
The parser can then attempt scalar construction from the same evaluation result;
whether an unsupported structural value can be accepted through that path needs a
reduced regression. Resolve the evaluator's own declaration origin into a published `EntityId` for every
address-of
and subobject form; that carrier change belongs to constexpr evaluation and
template-argument construction, not to canonical import.

A structural argument initialized with a namespace-qualified function address,
such as `constexpr Key k{&ns::function, 1}` for a function-pointer member, can
leave a comparison of its specialization referring to an undefined `value` symbol
at link time. The equivalent unqualified function-pointer member is covered by
`test_structural_function_pointer_member_identity_ret0.cpp`.

Missing field-layout and dependent base facts still fail closed. The
partial-specialization parser gap above remains separate.

Non-type-parameter and alias partial patterns still need substitutable canonical
environments before dependent fields can import concretely. Targets with an
instantiated class-template owner and nontrivial expansion patterns such as
`Wrapper<Tail>...` still need complete canonical publication. Callable pack
expansion is separate.
Member-pointer graphs containing opaque non-type specialization arguments fail
closed: the canonical substitutor preserves those ExprIds and cannot replace a pattern argument such as
`N` with
its concrete value. Publish substitutable parameter/value identity before
enabling those graphs; keep evaluator and overload-selection rules separate.

Canonical import fails closed for object-pointer element offsets outside the
canonical 32-bit range or targets without a published identity. Some qualified,
data-member, and complex array-element origins still arrive without a target, as
recorded above.

## Specialization selection still depends on the flat registry key
Exact and partial class-template selection gate a flat match on the canonical specialization identity
when the request and the selected declaration both publish one. Exact lookup consults the context-owned
identity registry (`ContextSpecializationRegistry`) before `gTemplateRegistry::specializations_`, so a
spelling/TypeIndex entry cannot override a declaration published under the resolved primary and converted
arguments. The process-global `gTemplateRegistry` still stores `SpecializationKey` by spelling and flat
argument projections; it never holds a context-local `TypeId`. A keyable request writes neither flat
mirror: completion and cycle state are context-owned, and a keyable exact specialization is published
only to `ContextSpecializationRegistry` (a flat `SpecializationKey` is written only when no canonical key
can be published). The class-template instantiation cache treats a canonical miss as authoritative.
The process-global `InstantiationQueue` and its flat `InstantiationKey` are now deleted: cycle state for
requests that cannot publish identity (unresolved primaries, packs, dependent arguments, template-owned
names, unbound concrete values, structurally modified declarators and omitted default arguments) is a
journaled flat-key in-flight set inside `ContextSpecializationRegistry`, so a speculative entry or exit
rolls back and two frontends never share a marker. The dead completion/failure queue had no reader and
was removed with it. The remaining boundary-6 work is to migrate the flat readers that still need
compatibility entries, retire `TemplateRegistry::specializations_`, `instantiations_` and the flat
`TemplateDeclTable` keys, and remove the generated `$hash`/`$pattern` names that can still collide for
same-spelled, same-argument specializations.

Bounded gaps that remain:

- Generated `$hash` and `$pattern` names still use the unqualified template spelling on the remaining
  paths. A namespace-owned **full specialization** whose member spelling conflicts with a distinct
  primary derives its label from the resolved primary's qualified spelling, so `one::Local<int>` and
  `two::Local<int>` do not share one type-map row or static-member symbol;
  `test_specialization_generated_name_namespace_collision_ret0.cpp` is the reversed-order regression for
  that collision. A **member-owned** specialization declared inside a concrete class-template
  specialization likewise keeps the owner-qualified generated label, so `Outer<1>::Inner<int>` and
  `Outer<2>::Inner<int>` do not share one `Inner$hash` row;
  `test_member_owned_generated_name_identity_ret0.cpp` covers this, and the concrete-owner early return
  is required for it. In both cases the qualified spelling is a label only, never a lookup or identity
  key; canonical identity decides lookup/selection/equality where keyable. Member-owned
  class-instantiation requests are identity-less here, so their label only disambiguates the flat cache
  key. Use-time generated-name validation does not strip `$hash`: every
  `TypeInfo::setTemplateInstantiationInfo` stamp site passes its resolved primary explicitly (the setter
  has no default), so a dependent or in-flight class-template owner publishes its primary
  `TemplateDeclId` on the row (journaled with the legacy type registry) and the fallback recovers the
  declared primary pattern from that id through `TemplateDeclTable`. A completed owner publishes the same
  id on its declaration node. Sites that genuinely cannot resolve a primary pass an empty id and stay
  fail closed; an architecture guard enumerates every stamp site and rejects a two-argument stamp.
  `TypeInfo` keeps the stamped base-template spelling for diagnostics and ordinary lookup, but it is not
  the deciding use-time key; a member lookup with no published primary fails closed. The inherited base
  template name is qualified with the deferred base's published definition namespace before the registry
  lookup, so two same-named bases in different namespaces cannot share one member row.
  The earlier `StructTypeInfo::base_classes` branch of that fallback is now
  retired: an already-instantiated owner resolves an inherited member through the
  base specialization's published primary `TemplateDeclId` -> `OwnerId` -> member
  `TemplateDeclId`, failing closed when the base has no published primary. Native
  rollback/isolation, a semantic wiring guard and the
  `inherited_member_ignores_published_primary` mutation cover that path, and
  `test_inherited_base_member_identity_ret0.cpp` pins the observable behavior.
  Source-level isolation of that specific branch remains open: supported spellings
  resolve the inherited member under its simple name and collide in the generated
  `Inner$hash` type-map row before the concrete-base branch is consulted, so
  generated-name retirement (item 6/boundary 8A) must land first. The dependent owner's arguments remain
  dependent and cannot compose concrete canonical values, so only the primary is
  published; that is the documented fail-closed decision for the owner-argument component. The `TypeInfo`
  publication uses the process-global legacy type journal, which does not isolate overlapping
  transactions from different contexts; moving it to context-owned storage is boundary-6 work. A native
  test rolls that field back inside `beginLegacyTypeRegistryJournal` (nested and targeted restore
  included); `test_dependent_owner_stamp_coverage_ret0.cpp` exercises a partial-specialization stamp
  site. Partial `$pattern` records, AST-address lazy-member keys and the remaining flat projections are
  the boundary 6/8A work; another spelling suffix is not identity.
- The exact-specialization top-level cv fallback is unusable when both sides publish canonical identity.
  A reduced trait that relies on `Trait<const T>` reusing `Trait<T>` must publish its own cv
  specialization. Code that genuinely needs cv stripping must go through a published partial
  specialization instead of the flat compatibility key.
- The identity replacement lookup keys member specializations with an empty enclosing owner at the
  class-instantiation call site. Member owner shapes are compared separately by the selector, but a
  gated-out member match whose owner cannot be published here still falls through to the primary.
- The generic wrapper gates and the partial-environment branch are still guarded textually because they
  need AST nodes and cannot be linked into the native harness. The decisions they delegate to have native
  helpers with behavioral mutation builds: `canonicalSpecializationSelectionAllowed`,
  `canonicalSpecializationOwnerShapeAllows`, and mutations that accept everything or reject an
  unpublishable side are rejected by the harness. End-to-end regressions cover plain-versus-member
  shapes, two member specializations under one owner, partials under different primaries and reversed use
  order. Behavioral mutation of the AST-dependent wrappers themselves remains open.
- Spelling-only exact-specialization readers resolve the declared primary and rebuild the context-owned
  key through `lookupExactClassSpecializationForReader` before falling back to the flat compatibility
  map. This covers specialization static members in constant evaluation and parser lookup, the
  structured-binding tuple protocol, the variable-template substitution existence check and the
  deferred-base worklist. A reader that cannot resolve a primary still needs the flat entries, so the
  maps cannot be deleted yet; the unqualified stem and generated-name paths also need to stop colliding
  before a source-level cache regression can isolate the routing decision. The reader clears a binding
  that the current canonical table cannot resolve before rebuilding its key, so a speculative rollback
  cannot leave a stale slot as the deciding value identity.
  `tests/test_specialization_reader_speculative_rollback_ret0.cpp` covers the spelling-only read after a
  rejected probe; it guards the end behavior rather than a stale binding in the reader's local arguments,
  which were unbound in the attempted repros.
- An identity-less generated-name TypeInfo row cannot prove a mismatch with a canonical request, so
  `ClassInstantiationCache::matches()` accepts it for an in-place upgrade. That keeps a self-referential
  exact specialization's static initializer on the row its earlier type specifiers already reference
  (`test_template_cycle_spelling_identity_ret0.cpp`), but it also means the same-spelling/same-argument
  cross-namespace collision can let a second request upgrade the shared row. This only affects rows with
  no published declaration identity; rows that publish identity still fail closed. Process-global
  generated-name rows are not transaction-rolled back; that is boundary-6 work, so do not rely on the
  upgrade rule for identity.

## Specialization identity registry follow-ups
`ContextSpecializationRegistry` journals only while a transaction is open, so ordinary parsing does not
grow the journal; marks carry a nesting depth, the journal length to restore and a generation counter. A
stale mark from a committed outermost transaction is rejected even when the next transaction has the same
depth. The two full-specialization publication sites share
`registerExactClassSpecializationWithIdentity`, and `TemplateDeclTable` keeps `keys_by_id_` for O(1)
owner/environment reverse lookups with rollback erasure. `JournalEntry` stores one previous value in a
variant rather than carrying both an `ASTNode` and an instantiation unconditionally.

The flat instantiation cache remains for unresolved primaries, packs, dependent arguments, template-owned
names and unbound values. Unsupported type arguments include arrays, member pointers, callables, ordered
declarators and excess pointer cv annotations. Generated names still index type and symbol maps.
Namespace-order source cases can pass through disambiguated names alone, so they cannot isolate the cache
routing decision.

Remaining low-priority follow-ups:

- Documentation claims must stay narrower than the committed artifacts: native unit coverage names exact
  cases (canonical keys, registry rollback/isolation, instantiation cache rollback/isolation, stamped
  primary selection and publication-order-independent reverse lookups), not every parser path. The
  AST-dependent wrapper gates keep textual guards rather than mutation builds.
- The canonical instantiation cache is authoritative only for concrete, non-template-owned class-template
  requests whose type arguments have no structurally modified declarator (pointer, reference, array, cv,
  member-pointer, callable or ordered-declarator shapes fail closed). Requests with an unresolved
  primary, packs, dependent arguments, template-owned names, concrete values without a published binding,
  or omitted default arguments still use the process-global flat key. The type-argument projection
  rebuilds every `pointer_depth` level with its per-level cv, so the declaration registry keeps
  `identity<int*>` distinct from `identity<int>`; a native regression publishes both through the
  registry. The cache-side structural guard is unchanged and architecture-checked. A canonical miss does
  not fall through to the flat `instantiations_` entry for keyable requests. Both keyable and unkeyable
  requests now use context-owned in-flight sets; the retired `gInstantiationQueue` had no remaining
  reader. Retiring the flat `specializations_`/`instantiations_` storage still belongs to boundary 6;
  `tests/architecture/flat_template_storage_inventory.tsv` ratchets every remaining read or write with
  a `boundary6-specialization-identity` removal target.
- The reversed-order instantiation-cache source regression
  `test_instantiation_identity_cache_order_ret0.cpp` publishes the second same-spelled primary after the
  first request and varies the argument across the two namespaces, so removing the canonical cache lookup
  does not make it fail. The qualified generated label on the full-specialization declaration path
  prevents the `$hash` type-map collision for identical spelling and arguments;
  `test_specialization_generated_name_namespace_collision_ret0.cpp` covers that path, and a header note
  plus architecture guard keep it non-vacuous. `test_template_identity_cycle_context_ret0.cpp` still
  varies its argument shape for broader cache coverage. Native tests cover distinct primary ids in the
  cache and reject dropping the primary from a specialization key; a source-level test that isolates the
  instantiation cache alone (rather than the declaration type-map path) remains open.
- A member template that names itself through its unqualified injected name while another primary with
  the same member name is visible still resolves the alias to a dependent placeholder when the canonical
  cycle guard rejects the re-entry. Reading a static member through that alias can then yield an
  incomplete value; materializing a second slot through the spelling-keyed queue is not a valid
  resolution. The alias placeholder must be rebound to the in-flight outer specialization when the guard
  returns a cycle; until then, keep the qualified spelling in self-referential member-template aliases.

## Qualified member-template member access still has spelling gaps
A namespace-qualified member class template on a specialization, such as `ns::Holder<7>::Slot<int>::tag`,
reports `Invalid left operand for '::'` even when the same member is reachable through the owner's local
scope. A partial member pattern instantiated with a user-defined struct argument, such as
`Outer<1>::Inner<Wide*>` where `Inner<T*>` is declared inside a full specialization, reports
`Missing identifier: Wide`; builtin pointer arguments such as `Inner<int*>` work. Both are member-name
resolution gaps, not generated-name identity failures, and belong to the adjacent boundary.

## Unqualified alias template through a using-directive in template arguments

An explicit template argument spelled as an unqualified alias template visible
only through a using-directive (e.g. `f<BoxAlias>` from global scope when
`BoxAlias` is declared in `abi`) fails substitution with
`Missing identifier: BoxAlias`. The same call succeeds with a namespace-qualified
`abi::BoxAlias` or from inside `abi`; class-template arguments resolve through
the directive, so the gap is in substitution lookup for alias-template
identifier nodes.

## Template-owned alias target depending on the outer specialization in TTP bodies

When a template-owned alias template whose target names the enclosing
specialization's argument (e.g. `Owner<short>::DirectAlias = Box<short>`) is
passed as a template-template argument to a free function template, the emitted
name is canonical and distinct, but body substitution can drop the concrete
outer binding and fall back to `int`. For `f<::Owner<short>::DirectAlias>(7LL)`
with `sizeof(TT<long long>)`, Clang evaluates `sizeof(Box<short>) + 7` while the
front end evaluates `sizeof(Box<int>) + 7`. Aliases whose target depends only on
their own parameter (`Owner<int>::Inner<char>::Alias = WideBox<V>`) are
unaffected.

## Member-template access through a template-template parameter does not terminate

A member class template reached through a template-template parameter qualifier
does not finish compiling: the front end stays in a non-terminating loop and has
to be killed by a timeout. The minimized shape is:

```cpp
template <class T>
struct Derived {
	template <class U>
	struct Inner { static constexpr int tag = 1; };
};

template <template <class> class Owner, class T>
struct Read {
	static constexpr int value = Owner<T>::template Inner<char>::tag;
};

constexpr int value = Read<Derived, int>::value;
int main() { return value == 1 ? 0 : 1; }
```

The same symptom occurs when `Inner` is inherited from a base instead of declared
directly; the original 27-line two-namespace repro also had two specializations
of the owner. Replacing the member template with a plain static data member
(`Owner<T>::tag`) compiles, so what was verified is that the member-template
qualifier under a template-template parameter triggers the loop; inheritance and
the constexpr initializer alone do not. The loop reproduces on an origin/main
build at b9081bba at verification time and on the current branch binary; both were
killed after a 15 s timeout (20 s for the original shape) with exit 137, and no
compiler process was left running. It is pre-existing and unrelated to the
base-class identity change. No regression is added because it would hang CI.

Next investigation: locate the repeated step in member-template name resolution
or instantiation when the owner is a template-template parameter, using a
debugger or a temporary bounded worklist guard. The loop cause is not yet known;
do not raise the CI timeout to accommodate it.

## Template-template variable-template initializer can become zero after another variable template

A multi-parameter template-template variable template whose initializer combines
the template-template parameter with another template parameter, such as
`sizeof(TT<U>)`, can be emitted with a zero initializer after another variable
template has been instantiated. The minimized repro is:

```cpp
namespace ns {
template <class T> struct Wrap { T value; };
template <template <class> class TT> constexpr long long holder = sizeof(TT<long long>) + 1;
template <template <class> class TT, class U> constexpr long long binder = sizeof(TT<U>) + 2;
const long long *a() { return &holder<Wrap>; }
const long long *b() { return &binder<Wrap, long long>; }
}
int main() { return 0; }
```

`binder<Wrap, long long>` has a zero `.rodata` initializer instead of 10, while
`holder<Wrap>` still initializes to 9. Making `binder` reference only the
template-template parameter (`sizeof(TT<long long>) + sizeof(U) + 2`) or
instantiating `binder` without the preceding `holder` instantiation produces the
expected value. The same zero-initializer behavior reproduces on the
pre-existing 52b956b1 binary with the holder-then-binder fixture; it is
pre-existing and unrelated to canonical data-symbol mangling. No regression is
added because the initializer bug is unfixed.

Next investigation: inspect variable-template instantiation argument substitution
and constant evaluation for `sizeof(TT<U>)` after earlier variable-template
instantiations, checking whether the template-template parameter binding or the
second parameter's TypeIndex is lost or stale when both appear in one dependent
type-id.

## Alias template targets resolve relative to the use site

An alias template declared in a namespace whose target names a same-named
template in an enclosing or sibling scope can materialize the wrong target.
The minimized repro is:

```cpp
namespace ns {
template<class T> struct Wrap { T value; };
namespace inner {
template<class T> struct Wrap { T value; long long extra; };
template<class T> using InnerAlias = Wrap<T>;
}
}
int main() { return sizeof(ns::inner::InnerAlias<int>) == 16 ? 0 : 1; }
```

The inner alias materializes `ns::Wrap<int>` (size 8) instead of
`ns::inner::Wrap<int>` (size 16), and the same failure occurs through a
template-template alias argument whose initializer uses `sizeof(TT<int>)`.
Direct `sizeof(ns::inner::Wrap<int>)` is correct. This is a pre-existing target
lookup-scope issue outside the canonical alias template-template argument
identity; the alias template-template runtime regression uses distinct target
spellings per scope and keeps record-typed variable templates to address checks.

## Record variable-template aggregate initializers are emitted zero-filled

A record-typed variable template with an aggregate initializer emits a
zero-filled data symbol:

```cpp
struct Payload { long long wide; short narrow; };
template<class T> Payload payload_holder = {19, 20};
const Payload *address() { return &payload_holder<int>; }
int main() { return address()->wide == 19 && address()->narrow == 20 ? 0 : 1; }
```

FlashCpp returns 1 while Clang runs the program successfully; scalar variable
template initializers are unaffected. Pre-existing and unrelated to canonical
data-symbol naming; no regression is added while the initializer bug is open.

## Taking a variable-template address inside an inline member body fails code generation

Taking the address of a variable template inside an inline member body can fail
with `Base variable not found in scope for ComputeAddress`. This is a
pre-existing codegen/address-of issue outside canonical data-symbol naming; no
regression is added while the bug is open.

## Constexpr class-member-template holders reference undefined symbols in member bodies

Reading a constexpr class-member-template holder inside a member body can leave
an undefined symbol reference. This is a pre-existing initializer/symbol issue
outside canonical data-symbol naming; no regression is added while the bug is
open.

## Same-spelled member variable-template owners resolve to the first namespace

An unqualified member variable template call in a namespace whose class owner
has the same spelling as an earlier namespace's owner instantiates through the
earlier owner:

```cpp
template<class T> struct Wrap {};
namespace a {
struct Owner { template<template<class> class> static constexpr int member = 11; };
}
namespace b {
struct Owner { template<template<class> class> static constexpr int member = 22; };
const int *p() { return &Owner::member<Wrap>; }
}
int main() { return *b::p() == 22 ? 0 : 1; }
```

`b::p` resolves to `a::Owner::member<Wrap>` and reads 11. This is pre-existing
and independent of alias/template-template argument identity; the new runtime
regression keeps reverse-scope member variable-template owners distinctly
spelled.

## Partial-specialization constraint atoms must be proven before selection

An unknown atomic result is not proof of satisfaction, so a
specialization whose constraint uses a construct the evaluator cannot classify
is conservatively skipped; extend the canonical/constexpr atom path instead of
treating that atom as satisfied.

## Partial patterns without a canonical environment still resolve their record by spelling

A partial class-template pattern whose canonical pattern environment cannot be
published still resolves its `StructTypeInfo` through the synthesized `$pattern`
name plus a per-declaration ordinal. That suffix only makes the synthesized
spelling unique; it is not identity and must not be used by a new consumer. The
environment-keyed record is authoritative whenever an environment exists, and a
missing record for a published environment fails closed.
`partial_pattern_name_fallback` counts the remaining name lookups.

The lookup remains only for named-concept and `requires`-clause bodies whose
constraint identity cannot be normalized, and for deferred dependent-alias forms
that cannot be reduced. Deleting it needs constraint normalization or
boundary-8A replay work, not a spelling heuristic. An architecture guard rejects removing the
environment-keyed
record or promoting the synthesized spelling to the deciding record, but it does
not retire this documented fallback; `partial_pattern_name_fallback` still
counts the remaining name lookups.

The class adapter still infers the enclosing-owner argument prefix by
subtracting the member template-id argument count from
`outer_template_args()` when a declaration does not record the boundary. Every
supported member-partial materialization records it explicitly; the inference is
kept only for declarations with no such producer and must be replaced when one
appears rather than extended with a spelling heuristic.

## Out-of-line member function template identity has unresolved shapes

The remaining shapes fail closed: the definition keeps no `TemplateDeclId`, and
instantiation continues to attach through the in-class declaration's first-use
path or reports `OutOfLineMemberNotAttached` (#1031) when no unique target
exists.

- Partial-specialization class heads such as `C<T*>`, `C<T&>`, `C<const T>`,
  and `C<T::type>` decline so they cannot adopt the primary owner's declaration.
  Pack-expanded primary heads (`C<Ts...>`) adopt it in both one-head and
  two-head (`Owner<Ts...>::Box<U>::f`) positions; only a declaratively variadic
  parameter accepts a trailing `...` in the head.
- A template-head and a trailing `requires`-clause are merged into one
  associated-constraint formula, so two-head overloads carrying both clauses
  identify their replay target, and three-head definitions with a member-class
  head clause, merged function clauses, or an operator declarator adopt the
  matching declaration. A clause that is present but unparseable still declines.
  `compareMemberTemplateConstraints` builds formulas for named concepts
  whose body is a simple requires-expression. It still fails closed for
  compound and nested requirements, decorated dependent parameter types inside
  an atomic constraint, variadic parameters, and dependent type structures the
  canonical importer cannot reduce. Constrained redeclarations with those
  formulas remain distinct rather than adopting a guessed declaration. An
  overload set makes the unresolved replay target ambiguous and fails closed;
  an owner with a single same-shape declaration still uses the existing
  structural first-use path.

## Constrained overload selection still has unresolved paths

Deduced and explicit ordinary member-template calls evaluate associated
constraints, exclude candidates whose constraint is proven unsatisfied or whose
`Unknown` outcome comes from a concrete, unclassified atom, and rank tied shapes
by partial ordering, constrainedness, and subsumption. Incomparable or
undecidable ties are diagnosed with `AmbiguousMemberFunctionCall` (#1703) at the
member-name token instead of selecting a body; an `Unknown` outcome with
structurally dependent arguments only keeps the declaration visible to the
enclosing requires-expression and cannot choose a body. Address-of and
conversion-function-template selection use the same proven-only rule, so an
`Unknown` outcome cannot make a candidate viable. What remains is
producer-side: a candidate whose constraint depends on an atom the evaluator
cannot classify is rejected rather than instantiated, so those valid programs
stay ill-formed until the canonical/constexpr atom path classifies the trait.
The same conservative rejection applies when partial ordering has no
`TemplateDeclId` or an unmigratable canonical signature, or when subsumption
cannot key two declarations by corresponding template parameters; none of these
cases is resolved by spelling-based identity or by selecting a first candidate.
Explicit calls key each addressed overload by its declaration identity, so
overloads that take the same template arguments do not share one cached body.
A replayed member-template body keeps the identity of its already-instantiated
owner instead of being rematerialized with the enclosing template's arguments,
which keeps the owner's static members visible, and substitution forwards the
concrete call arguments so a value overload is not outranked by a pointer
overload on an empty argument list. An ambiguous qualified explicit call is
reported at the member-name token.

## Base resolution still depends on registry keys

In-flight and dependent base requests can lack a concrete class result and
still need a registry key. Some instantiator cache probes use the generated
name to find an existing type. Signature replay and member-alias callbacks
still take only the declaration. Qualified member selection and deferred replay
also use owner-relative keys. The legacy lookup for unresolved names can still
accept short aliases and namespace suffixes outside the intended scope. Removing
these paths requires publishing the selected specialization and member identity
through the remaining registry adapters.

## Legacy owner-relative member template key remains

Namespace-qualified bridge keys preserve the enclosing namespace for member
class templates with a published owner `TemplateDeclId`; plain nested classes
still resolve by `EntityId`. The legacy `Owner::Box` key stays for callers not yet
using published owner identity; retire it once they migrate.

## Nominal import gaps are publication gaps, not importer gaps

`UserDefined` and `TypeAlias` indexes import as `UnmigratedNominal`. All 203
distinct `UserDefined` request shapes carry no published declaration `EntityId`, and
`TypeAlias` never reaches the adapter at all because the parser resolves
`using`/`typedef` uses to `Struct`/`Enum` before import. There is nothing for an
importer to read.

A class-template instantiation is the common `UserDefined` case, and its canonical
identity is a `TemplateSpecialization`, not a `Record`. Importing the pattern
declaration's `EntityId` would collapse distinct specializations into one, so these
shapes need a dedicated specialization publication path; that is boundary-6
structural-key work, not adapter wiring. Opaque indexes and unresolved dependent
names stay deferred for the same reason.

Do not add a nominal dispatch that reads an entity the producers never publish, and
do not pin it with a harness stub that fabricates one: a host test with a stubbed
`tryGetTypeInfo` proves the code compiles, not that any program can reach it.

## Expression parsing can overflow a 1 MB native stack

The nested NTTP-field regression
`test_nested_inner_value_pack_member_field_ret0.cpp` overflows during compilation
with a 1 MB reserve. The nested type-pack field regression fits at 1 MB; that
result does not establish stack safety for the NTTP path. Surrounding template
materialization still needs smaller frames and bounded scheduling.
Parenthesized `requires` operands in concept definitions can also overflow a
1 MB stack in expression parsing before constraint evaluation starts, for example
`Base<T> && (requires(T value) { value.probe(); } || __is_integral(T))`.
The remaining overflow above is in expression parsing, before constraint evaluation.

Persistent payload handles and out-of-line argument vectors are not reclaimed
when rolled-back probes abandon entries; they remain allocated until process
exit. Spans into these vectors remain valid only until their next mutation.

## Pack substitution rollback and diagnostics remain incomplete

Runtime function-parameter fold replay still uses its separate legacy adapter.
The legacy structural matcher still has its 64-level nested-argument guard.
Alias and variable-template substitution still have flattened input adapters
that need migration to grouped bindings; nested pack NTTP aliases remain
unsupported through those adapters. Remaining base-template-id gaps are tracked
separately.

C++20 permits observable class-instantiation effects before a later deduction
failure and requires errors in separately instantiated bodies to remain hard
errors. These required effects must not be rolled back with candidate-local
state.

Complete signature substitution can still retain earlier component identities
after a later failure, and nested callable signature objects are shared by the
legacy representation. Establish owned candidate signature storage before
extending rollback across that walk.

Owners outside those stores, such as a `QualifiedIdentifierNode` or a copied
`TemplateArgInfo` held by the AST/template registries, are not yet enumerable, so
in-place rewrites of those external owners remain outside the boundary. Legacy
AST nodes, parser publication, and direct `TypeInfo` field writes that bypass
the mutable accessor and mutator API still need an owned transaction boundary,
and production speculative parsing is not yet routed through it. Do not wrap the whole materialization
path in the transaction or
erase required dependency instantiations. Expansion contexts that still use the
flat legacy adapter remain dependent
instead of producing the diagnostic.

## SEH finally funclet termination is conservative in return-flow diagnostics

The control-flow analysis models a Windows `SehFinallyCall` as a call that can
return normally or throw to the active enclosing handler. It does not yet
summarize its out-of-line `__finally` body. Consequently, a value-returning
function whose finally body always throws, calls a `[[noreturn]]` function, or
loops forever can receive a conservative missing-return warning. SEH is a
target extension, separate from the C++20 try/catch paths that are analyzed
directly. A future implementation should compute funclet return/throw summaries
and use them at each invocation, preserving its individual continuation and
exception context.

## Complex deep struct aggregate braces still use native parser recursion

The aggregate member-store emitter traverses bases, members, default member
initializers, struct array elements, array shapes, initializer lists, and
zero-fill with explicit continuation frames and worklists. Array brace
initializers keep their dimensions on an explicit parser stack, and single-member
aggregate struct chains are parsed without native recursion. Struct braces with
multiple members, designated initializers, or non-aggregate/constructor paths
still recurse through `parse_brace_initializer`.

## WSL front end crashes while processing the libstdc++ `<typeinfo>` test

On Ubuntu 24.04 under WSL2 with a Debug compiler build (`make main CXX=clang++`), running
`x64/Debug/FlashCpp tests/std/test_std_typeinfo_ret0.cpp` preprocesses the
header and then SIGSEGVs (exit 139) before producing an object. GDB places the
fault in `std::optional<ASTNode>::has_value()` on a null optional, called by
`ConstExpr::Evaluator::resolve_constexpr_member_source_from_initializer` for
`__name` while evaluating the array subscript in `type_info::name()`. The
evaluation occurs during IR generation through
`AstToIr::tryEvaluateAsConstExpr<TernaryOperatorNode>`. This front-end failure
means the test still does not reach its Itanium symbol-mangling check on WSL.

## Legacy flat consumers cannot yet handle interleaved pointer/array declarators

Canonical `TypeId` identity is authoritative where imported, but unmigrated
consumers still read flat pointer/array projections. Member layout and constexpr
member sizing consume the ordered declarator spine, so an interleaved member
such as `int (*cells[3])[4]` keeps pointer-sized elements and pointer alignment
instead of the flat base element size. Constexpr member typing also prefers the
published member `TypeId` when one exists.

Local array objects allocate their full ordered element count and a
reference to such an array holds the array address instead of dereferencing it
as a value. Value `auto`, `auto&`, and `auto*` deduction preserve the ordered
spine, including array decay and address-of. Identifier lowering asks sema's
published canonical `TypeId` whether the type denotes an array instead of
re-reading ordered declarator syntax. Instantiated reference-to-array parameter
bounds are materialized onto the type specifier before that canonical query.
Array-member lvalue-address lowering emits the member address for every
array member, so direct member-array reference arguments receive a real address
instead of an unemitted temporary. Conditional array branches consume their
annotated array-to-pointer conversion without dereferencing the materialized
address again. Subscript lowering distinguishes a pointer-to-array declarator
from an array object even when the declaration retains array extents for its
pointee. Builtin unary `*` consumes sema's canonical `[conv.array]` plus
`[expr.unary.op]` result type, so an interleaved array selects a
pointer-to-array element instead of the flat base type. Pointer arithmetic
decays array operands to their ordered element type and scales offsets by the
canonical pointee size. Identifier and qualified-global array detection
consults the sema canonical declaration/type predicates instead of the flat or
ordered projection. Remaining flat readers are compatibility projections for
non-projectable shapes, with named removal targets and a ratcheted inventory.

## Ordered-declarator size fails closed when the canonical import is unmigrated

An ordered declarator's array extents come from the canonical array shape, not
from `DeclaratorComponent::payload`. Two bases still import as
`UnmigratedNominal`, so an ordered operand with an array outside its outermost
pointer has no canonical object size:

- a template-parameter element in a pattern, such as `T (*[2])[4]` in
  `test_template_pattern_interleaved_declarator_ret0.cpp`; a dependent sizeof
  operand is deferred, so this is a gap only for a consumer that reaches the
  pattern type without substituting it first.
- an alias to a nested class of a class-template specialization, such as
  `using Inner = Outer<int>::Inner; sizeof(Inner (*[2])[3])`; the type-id form
  fails closed with `IncompleteSizeofOperand` instead of reporting the 16-byte
  array of two pointers.

Needed: publish the nominal entity for these bases so the canonical array
import can size them. Until then the query returns 0 and the sizeof-operand
rule rejects the operand rather than reading the spine payload.

## Omitted array bounds live on four legacy template-argument representations

`sizeof(T)` and `requires { sizeof(T); }` in a function or class template reject
`long long[][3]` and `int[]` instead of reporting the inner or element extent,
and `sizeof(identifier)` of a declaration with an omitted bound reaches the same
canonical `Array(unknown, Array(N, T))` shape in codegen and constant
evaluation. A misplaced omitted bound is diagnosed where it is written in
declarators, type-ids, and template arguments, so it cannot collapse to `T[]`
and surface later as an unknown-bound `sizeof`.

The remaining gap is representational: `TemplateTypeArg`, `TemplateArgInfo`,
`TypeIndexArg`, and `ResolvedAliasTypeInfo` each carry
`has_unsized_outer_array_dimension` beside the known inner extents. Boundary 6
replaces them with the canonical template-argument identity, and until then
every new representation of a template argument must carry the omitted-bound
bit or `sizeof` and requirement validity will disagree again.

## Alias template-parameter facts are projected per materialization site

`resolveAliasTypeInfo` keeps a target such as `using A = T[5]` as the structural
`TemplateDeclId` and parameter index plus the target spelling. The spelling is
only a lookup key for `ExpressionSubstitutor`'s name-keyed substitution map and
the `has_template_parameter_identity()` gate; declaration identity is the
`TemplateDeclId` and index pair.

Three sites materialize a specifier from that resolution and must project the
facts: `resolveTypeInfoToTypeSpec`, `applyResolvedAliasModifiers` in
`ExpressionSubstitutor.cpp`, and the typedef branch of `parse_type_specifier`. A
new site that builds a specifier from a resolution can omit the projection and
silently fall back to the placeholder row's spelling, so the invariant is that a
resolution result should project itself when it is materialized.

## Flat pointer depth still differs from the canonical pointer shape

`canonicalPointerShape` in `CanonicalShapeQueries.h` is the single answer for
pointer presence, pointer depth, and per-level cv: one walk reports `depth`,
`member_pointer`, `function_pointer`, and the cv of every level, ordered
outermost-first. `canonicalIsPointer`, `canonicalPointerLevelCount`, and
`canonicalCopyPointerLevelCvs` delegate to it, so the three facts cannot
disagree, and `projectCanonicalDerivedShape` writes it into the flat
innermost-first order. The canonical structural `__is_pointer` answer also
reads it.

The compatibility projection still encodes two shapes differently, so its raw
depth is not a substitute for the query:

- A function pointer is one canonical `Pointer`. The flat syntax stores an
  implicit `FunctionPointer` category (flat depth 0) or an explicit level on a
  `Function` category (flat depth 1); both import to depth 1.
- A member pointer is canonical depth 0 with `member_pointer` set and no
  object-pointer presence, while the flat declarator still stores one pointer
  level plus the member owner. A pointer to a member pointer is canonical depth
  1 with `member_pointer` set. A directly spelled `T C::**` declarator records its
  member-pointer and ordinary pointer operators in the ordered declarator. Trait
  import still recovers outer pointers from flat alias and `decltype` projections.

Measured over the source suite at the sampled import sites: 22,746 Supported
imports, 153 whose canonical depth differs from `runtime_pointer_depth()` (72
spell a callable with the function-pointer category, 64 are member pointers,
and 17 are other shapes whose flat runtime depth and canonical chain differ),
and 0 per-level cv differences where the depth matched. Consumers that need
presence, depth, or cv read `canonicalPointerShape` directly; trait operand
classification does too. The compatibility projection is written from that
shape in the flat order. Other flat readers still fail closed for non-projectable
shapes; remove this entry when those consumers migrate and the projection fields
are deleted.

## Opaque type-identity terminals still fall back to `TypeIndex`

`equalTypeSpecifierIdentityImpl` and `hashTypeSpecifierIdentityImpl` share
one canonical structure: outer-first declarator components (alias-composed, with
per-level pointer cv and array extents including an unknown bound) plus a
terminal identity. The terminal is a builtin kind, a published record/enum
`EntityId`, a callable signature, or a class-template specialization. The pair
therefore merges a typedef with its underlying type and keeps distinct
specializations and per-level cv distinct, and it stays publication-independent
because no canonical `TypeId` is compared or hashed and no nominal layout is
required.

Shapes with no canonical terminal and a valid `TypeIndex` still compare and hash
by that index: 146 `UserDefined` indexes (109 unresolved template-parameter
names without a `TemplateDeclId` and 37 other opaque indexes), 40 structs with a
type index and no entity, 29 pre-deduction `Auto`, 11 structs whose entity
cannot take over while the other side stays unpublished, and the injected class
whose entity is shared across specializations
(`test_injected_identity_ctor_dtor_expressions_ret0.cpp`). A shared placeholder
would merge distinct types, so those pairs keep that fallback until identity is
published for them. An opaque terminal with an invalid `TypeIndex` is never
identified by the placeholder: it uses the template-parameter declaration/index
or the normalized spelling, and fails closed when neither exists, so distinct
unresolved names and placeholders cannot silently merge. A member pointer with
no published owner likewise uses its class name or fails closed, and a callable
terminal without any signature is a hard error.

## Derived pointee readers keep a flat fallback for unimportable types

Indirect-call dereferences, arrow pseudo-destructors, member-access dereferences,
and QualLookup member-pointer results project published canonical pointee or
member-pointer shapes. The flat peel remains only for `UnmigratedNominal` and
`UnmigratedCallable` imports, with `flat-projection-field-deletion` as its removal
target; other import statuses fail closed. `arrayElementType` and range-for still
have one flat emptiness/row-bound check each.

## Flat pointer and array fields are still required

The flat pointer-level and array-dimension fields remain only as compatibility
projections. Each reader has a named removal target below; migrated canonical
paths have zero flat reads, and the per-file inventory must keep ratcheting down.

`ConstExprEvaluator.h` has no reader left: same-type constexpr object reuse
decides from `canonicalTypeSpecifierIdentityEqual` over the two object types, so
a typedef spelling of one record shares while a different record, a per-level
pointer cv difference, or a different array extent does not.

`ConstExprEvaluator_Core.cpp` keeps thirteen readers in three groups:

- **Result-shape peels** in `tryGetConstexprSubscriptResultType`, pointer-to-member
  arrow access, and unary `*`. They are the source of the flat
  `EvalResult.exact_type` that the rest of the evaluator still consumes through
  `set_array_dimensions` and `remove_pointer_level`, so they cannot be migrated
  on their own. Needed: the boundary 12 constexpr value model, whose `EvalResult`
  carries the canonical `TypeId` and drops the flat exact type. Do them then, not
  before. A `requireCanonicalShape` peel is not a substitute today either: local
  nominal records import as `UnmigratedNominal`, so a canonical pointee or
  element would throw for `test_constexpr_ptr_arrow_local_struct_ret0.cpp`,
  `test_constexpr_ptr_member_call_ret0.cpp`, and
  `test_constexpr_lambda_copy_state_ret0.cpp` until those entities are
  published.
- **Structural descriptor writers**: `makeStructuralArrayValueIdentityImpl` and
  `make_member_type_spec` copy `StructMember` descriptor fields into the
  structural value and type-spec payloads. Needed: the boundary 12 structural
  value carriers; these are writers for consumers that still read those
  descriptors, so they move with the value model.
- **`sizeof` over a class member** reads bound expressions from `DeclarationNode::array_dimensions()`;
  the reader gate excludes declaration receivers spelled `.` or `->`.

`Parser_Templates_Function.cpp` keeps three readers that copy
`TypeInfo::TemplateArgInfo` flat fields into a `TemplateTypeArg` for the legacy
`TemplateRegistry` specialization lookup. Needed: the boundary 6 template
argument identity and the deletion of the flat `TemplateArgInfo`/`TemplateTypeArg`
projection; until then these are writers for a consumer that is not shape-based.

The inventory is 765 type-shape reads across 66 files, all compatibility reads with named
removal targets in `tests/architecture/check_flat_reader_paths.py`; migrated canonical scopes
have zero reads. Member array extents in aggregate and static-member initialization come
from published canonical member `TypeId`s; the flat descriptor remains only when no type was
published. `TypeTraitEvaluator.cpp` keeps flat reads only for unimportable operands.

## static_cast qualification covers references and composite components, not general conversion validity

The check classifies only casts whose source and target terminals are the same
type and whose components are similar. A `static_cast` that changes an array
bound between two known bounds, binds a reference to a non-similar referent
(for example `int**` to `const int* const* const* const&`), or converts between
unrelated pointer-like types is still accepted because no pass validates the
remaining conversions ([conv.ptr], [conv.mem], array-bound similarity, or a
user-defined conversion sequence). `UnmigratedNominal` still uses the identity
shape as a fallback.

Functional-cast spelling is still classified as a static_cast conversion even
though [expr.type.conv]/1.1 makes a single-expression functional cast
equivalent to the corresponding C-style cast, which may perform a const_cast.

## Some named-storage lowering still uses names

The direct `StringHandle` global-return path and other name-based load and
assignment LEA sites still require migration to published declaration identity.

## Native doctest target is not covered by the primary CI

The host-native unit tests in `tests/FlashCppTest/FlashCppTest.vcxproj` call
compiler helpers directly, so a helper API change can break them while the
source-level runner stays green: the primary CI workflows build the compiler and
run the source tests, not the doctest binary. Keep those call sites in sync when
changing helper signatures. On this Windows host the doctest unity TU currently
also hits a clang-cl out-of-memory failure before reaching test code, so a
minimal MSVC translation unit is a useful API check.

## Assignment/init still has unresolved ownership paths
Built-in assignment and comma result types, forwarding-deduction categories, same-type copy/move
selection for published glvalue initializers, throw operand canonical types and top-level direct-call
arguments in forwarding deduction come from semantic analysis. Local copy-initialization from an lvalue
or xvalue publishes the selected special member on the initializer expression; lowering prefers that fact
and the published source value category. For published initializer expressions, sema selects the
same-type constructor by real reference binding: non-explicit own-type reference constructors in
`member_functions`, retained deleted special-member declarations and materialized constructor templates
are ranked by conversion rank, referent cv, rvalue-reference binding and non-template preference. The
published winner carries its ICS, flags and use-site location, and deleted/access diagnoses follow the
selected declaration on that path; the fact is the sole authority for published initializer expressions.
Inherited/base constructors are not ranked by this selector (copy/move constructors are not inherited per
[class.inhctor]/1). Paths without a published initializer expression use a sema-owned class-level view
over the same candidate set. Deleted and access diagnoses follow the selected declaration in
constructor-call, initializer-list and codegen paths. Volatile sources are rejected when no same-type
constructor can bind volatile, including local copy-initialization, member initializers, return
statements and by-value parameters; by-value parameter annotation keeps the existing plain-object-copy
ABI. Return statements read the published same-type constructor/selection result and the published source
category. A returned parameter is not an elision candidate, so its constructor is selected with the
[class.copy.elision]/3 rvalue-first phase for by-value parameters and the lvalue phase for reference
parameters. Calls nested under member access, casts or subscripts and ternary arguments read the shared
expression-type query, with casts using the published source category. A qualified id-expression naming
a non-static data member in an unevaluated operand has no object expression and remains resolved through
the qualified member declaration.

Remaining gaps:

- Template class patterns and explicit-specialization patterns do not publish a canonical owner or
  alias-parameter identity while their bodies are parsed, so `classifyDeletedSpecialConstructor`
  reports no canonical decision there. The three constructor-parsing sites (regular class,
  non-member partial specialization and member partial specialization) then apply the bounded
  `legacyPatternDeletedSpecialKind` rule, which recognizes the owner by resolved TypeInfo identity
  and keeps source spelling only as a lookup key. A published canonical "not a special member"
  decision is never overridden. Sema's implicit-twin filter and the canonical schema use the real
  referent shape independently.
- Canonical record constructor schemas publish deleted copy/move/default declarations from their real
  signatures with reference kind, cv and the canonical referent as parameter TypeIds, so canonical
  constructibility sees the deleted same-type candidate. `--dump-sema-facts` prints the winner fact and
  candidate ranks recomputed from the current AST for a limited set (own-type reference constructors
  currently in `member_functions` and `deleted_constructors`); the ranks are not stored, and
  inherited/base candidates and template provenance are not shown.
Remaining identity and signature work is recorded in [migration progress](MIGRATION_PROGRESS.md).

## Residual defaulted-copy subobject limitations
Explicitly defaulted copy constructors inherit subobject deletion. For `D(const D&) = default`, the
classifier requires each directly classified subobject copy to bind a const source: a user-provided `M&`
copy, a private `M(const M&)` and an explicitly defaulted `M(M&) = default` all block the enclosing const
copy, while a cv-compatible defaulted copy still descends into its own subobjects. A mutable defaulted
copy (`M(M&) = default`) still accepts any accessible subobject copy for an unqualified source and
descends into its own subobjects; the const-binding requirement applies only to const-qualified sources.
The structural walk still leaves two edges unproven: a deferred base (a dependent base whose type is not
resolved while the pattern is parsed) and a subobject whose `StructTypeInfo` cannot be resolved. Such
edges are skipped, not dereferenced and not treated as usable copies; deletion that exists only behind
one of them is therefore not detected. Non-deferred bases are followed, and inherited data members are
reached through the base's own `members`; a deferred base's members are necessarily out of reach. Making
those edges decidable is follow-up work.

## Implicit copy of array data members does not copy every element

FlashCpp's synthesized copy constructor does not copy all elements of an array
data member. For example, copying a class whose only member is `long long a[2]`
leaves the destination's `a[1]` at its old value. Regressions must not assert
later array elements until memberwise copy lowering iterates every element.

## Copying a union with a move-only variant member hits an internal error
Copying a union whose variant member has a deleted copy and a usable move, such as
`union U { MoveOnly value; };`, fails with
`Fatal error: ConstructorCallOp missing resolved constructor for 'MoveOnly'`. Union copy lowering needs
to select and emit the variant member's constructor explicitly before this can be supported.

## Abstract virtual bases keep a mutable referent in implicit copies

The subobject walk follows every base regardless of virtualness, so an abstract
class with a virtual base whose copy constructor is `M(M&)` makes a derived
class's implicit copy ctor take `Concrete&`. clang 18 accepts
`Concrete(const Concrete&) : Abstract(other)` in this case, while g++ 13 and
FlashCpp emit `Abstract(Abstract&)`. There is no stable cross-compiler oracle,
so no regression pins either behavior. Aligning the walk with
[class.copy.ctor]/8's treatment of virtual bases of abstract classes is pending.

## Non-scalar aggregate members in a constructor initializer list still fail

A non-empty aggregate member larger than 64 bits that is value-initialized from
a constructor initializer list, such as `struct Inner { unsigned long long a;
unsigned long long b; }; struct Outer { Inner value; Outer() : value(0) {} };`,
including through a class template, fails with the
`Non-scalar aggregate member value must have object storage` diagnostic. An
empty `Inner {}` is accepted, so regressions must use a non-empty aggregate
wider than 64 bits; constructor member-initializer lowering needs to allocate
and copy a complete aggregate object.

## Long comma chains still misbehave

A comma chain of roughly 2,000 terms segfaults. Bare function identifiers in
forwarding deduction still decay to `FnPtr` in FlashCpp while clang and GCC
deduce a function reference; the regression pins the FlashCpp behavior as a
control, not a C++20 conformance check. Member and free `operator,` overloads are parsed and lowered as
calls, so their selected return type and value category are authoritative.

## Published expression result validity

`decltype` calls `SemanticAnalysis::resolveBinaryOperatorOverloadResultType`, and
normalization exports sema's inferred member/free operator result into
the `ExprId` result arena with an `IsOperatorResultPublished` flag. Losing the
overload or its type clears that flag. A separate `IsResultPublished` flag marks
every published expression result; it is cleared when the slot loses its type
and is checked by the general type query and `expressionSemantics`. The decltype
result query keeps the selected declaration's spelling and reference shape; it
does not compare against the published canonical type because alias, auto-return,
and owner-based self-reference paths legitimately produce different canonical
shapes.

A slot refresh reuses the `ExprId` it already carries, so a conversion annotation
cannot orphan its arena record; a refresh that changes type, category, or cast
also clears the specialized authority flags. When a slot is genuinely replaced by
a different result id, the old record's authority flags and dependent
ExprId-keyed facts are retired before the slot stops reaching it.

A slot can also carry an `ExprId` or `CanonicalTypeId` minted by a different
semantic arena during template replay or speculative parsing. Queries validate
the arena record, its authority flag, and the current `TypeContext` range before
materializing a published type, so a stale id cannot abort a debug build at the
`TypeContext::get()` assertion. Normalization only clears a published flag when
its slot is actually engaged; it never dereferences a disengaged `optional`.

## User-defined conversion identity gaps

A user-defined conversion sequence is ranked by its second standard conversion
sequence only when the plan carries a canonical structural key for the selected
conversion. Conversion operators are keyed by the canonical conversion-target
`TypeId` plus its cv/ref shape, substituted with the declaring class's template
arguments; converting constructors by a canonical parameter-shape `TypeId`
built from the published constructor schema (order-independent and
substitution-aware); and conversion function templates by the interned
`TemplateDeclId` plus deduced-argument specialization key. Equal keys mean the
same declaration and argument list; no key means no standard tail and an
unordered sequence. Derived-to-base tails carry their base target `TypeId` into
the comparison, so two overloads sharing one conversion function are ordered by
the closer base while distinct conversions stay indistinguishable. The generic
pointer-target comparison is skipped for user-defined sequences so it cannot
bypass that identity.

A conversion function template key includes the declaring class's canonical
specialization when that class is a class-template instance, so clones in
different specializations stay distinct. A plain class is keyed by the member
declaration alone. When the declaring class's specialization cannot be
published, no key is produced rather than falling back to a spelling or a
sibling specialization's key.

Remaining gaps: a lambda-closure conversion, a constructor with no published
schema entry or declaration, a deduced argument without canonical identity (a
pack, dependent argument, template-template argument, or unrepresented non-type
value), and any conversion whose target or parameter shape cannot import
structurally publish no key and stay unordered. Constructor templates still use
a within-snapshot compatibility key from both selection routes; it is not durable
identity. The compatibility conversion tails remain where canonical import
fails, and the ordered-declarator compatibility path still defers derived-to-base
and deeper callable-component conversions.

The address-of qualified-member conversion route maps its conversion plan through
the shared argument-info helper, so the canonical class target of a member-pointer
conversion reaches overload ranking. Pointer-to-member targets are compared toward
the derived owner while object-pointer and reference targets are compared toward
the base; unrelated owners stay unordered.

Full durability needs member-function and constructor declaration entities:
`FunctionDeclarationNode` has an `entity_id()` slot that is only stamped for
free functions, `ConstructorDeclarationNode` has no `EntityId` field, and
constructor templates have no `TemplateDeclId`. Publishing those entities keyed
by owner entity plus declaration shape is boundary-6 registry work; no spelling,
location, address, or hash fallback is used in the meantime.

## An alias to a function type can lose its designator during reference lowering

Given `using F = int(short) noexcept;`, using an `F&` parameter as a value
can reach reference-load lowering as an object with no runtime size. A function
designator needs function-to-pointer conversion under `[conv.func]` when used
in `return function;` for a `bool` return type.

## Out-of-line static data member definition edge cases

Two boundaries remain: a repeated out-of-line definition is accepted as another
attachment instead of producing a redefinition diagnostic, and the class-template
conflict check covers concrete arithmetic member types; a dependent element type
is validated against the instantiated declaration.

An assignment through an unparenthesized qualified chain that names a member
class template or a nested owner (`Outer<T>::Inner<U>::data = 1;`) is currently
lowered as a discarded value expression rather than an lvalue store, so the
write has no effect; parenthesizing the chain keeps it an lvalue. This belongs
to the statement-versus-declaration qualified-name disambiguation, not to the
out-of-line definition itself.

The out-of-line declarator-id carries the owner's class `OwnerId`, but the
legacy type registry is still spelling-keyed. The owner spelling therefore
remains on the declaration as the lookup key, and the carried identity is only
cross-checked against the spelling resolution. The registry must answer by
`OwnerId`/`EntityId` before the spelling can be removed. A template-id owner
whose resolved struct declaration has no published entity (for example an
explicitly specialized class template) carries no identity and stays on the
spelling path.

## NRVO coverage and exception lifetime
Sema publishes one declaration-keyed NRVO fact per normalized function body, and lowering consumes that
fact instead of re-deriving identity, return ordering or block ancestry from AST tokens. Safe NRVO covers
named locals in nested blocks, top-level locals in lambda call operators and regular functions, and
multiple returns. A candidate is rejected when any other return at or after its declaration can execute,
because that exit would have to construct a different object over the live local. Returns that precede
the declaration, throws and returns inside nested lambdas or local classes do not prevent elision;
returns inside SEH `__try`/`__except`/`__finally` bodies belong to this function and are included in the
scan. The ordering rule is conservative lexical order rather than full reachability, so a return on a
mutually exclusive branch after the declaration still blocks elision. The return site claims the hidden
slot only when the expression's published `ExprId` is in the fact's exit set; a conflicting exit such as
a return of a catch handler parameter blocks elision for the whole body, including other returns of the
candidate.

Hidden-return calls through free functions, static members, ordinary member functions, virtual dispatch,
function pointers, function-pointer data members and member-function pointers construct directly in the
caller destination in both return expressions and local initializers; no temporary return slot or
caller-side copy is emitted. Conditional receivers forward the destination to the selected branch call.
Only the expression that constructs the result receives the destination, so receivers and arguments still
construct into their own storage. Destination matching ignores top-level cv, so `const T x = make();`
still elides even when `T`'s copy constructor is deleted. Constructor-initialized and call-initialized
struct locals with destructors reserve a construction flag in the prologue, set it only after
initialization completes and clear it after destruction; exception cleanup checks that flag so an
incomplete callee local or caller destination is not destroyed and a later declaration in the same frame
cannot observe a stale flag. A result constructed into the hidden return slot is also registered as a
function-scope cleanup action with its own completion flag, so a later destructor or finally action that
throws destroys the completed result exactly once.

Remaining gaps: conversion-operator initialization and copy-initialization from a function call are
unsupported; small aggregates returned in registers still initialize through the ABI result temporary, so
copy-initialization from such a call is not elided and still requires an accessible copy or move
constructor. Initialization paths that bypass the tracked struct-initialization tail, such as some array
and member-aggregate forms, leave lifetime gaps.

## Remaining namespace-scope initializer lowering gaps

Remaining gaps:

- A namespace-scope reference initializer that needs a runtime pointer value
  (for example `int& r = *p;`, a reference-returning call, or a reference to a
  reference member or bit-field) cannot be expressed as a static relocation and
  fails closed with `StaticReferenceInitializerRequiresConstantAddress` (#1518).
  Binding a reference to a prvalue is materialized only for a scalar constant.
- There is no dynamic global initializer for a reference whose referent address
  is produced by a conversion function. The reference- and value-returning forms
  (`int& r = A();` and `const int& r = A();` with `operator int&()` or
  `operator int()`) are diagnosed with
  `StaticReferenceInitializerRequiresConstantAddress` (#1518) instead of
  materializing a zero-valued temporary. Local references and namespace-scope
  references to statically allocated objects keep their existing lowering.
- Namespace-scope `using`-directives are not consulted during detached
  evaluation.
- Inline and nested namespace variables can be emitted with a name that does not
  match their reference (`undefined reference to 'N::a'`), which is a separate
  symbol-emission gap.

## Constexpr member access requires an unqualified object spelling

An object expression spelled as a qualified name, such as
`Holder::constant.first`, reaches the generic "Complex member access expressions
not yet supported" path even when the member is a direct member of the object's
own type. Member lookup resolves identifier, nested member access, call result,
and array element object expressions. Needed: resolve a `QualifiedIdentifierNode`
object source and feed its materialized object into the same member lookup.

## Constexpr aggregate reference parameters lose namespace-scope arguments

A constexpr function with an aggregate reference parameter reports
"Dangling reference binding in constant expression" when the argument is a
namespace-scope constexpr object, before member lookup runs; the same function
called with a local object works. The argument binding, not base subobject
member lookup, needs to keep the namespace-scope object's identity.

## Subscript storage follow-up architecture

Runtime storage describes what each temporary holds, but two consumers
still infer semantics from it. `ReturnOp` should carry explicit by-value versus
reference intent instead of consulting per-function `TempVar` lvalue metadata;
that is also where direct SysV 9-16-byte aggregate returns from an address need
ABI-aware copying. Subscript lowering should pass an explicit selected-object
kind (array versus scalar) instead of treating `ContainsAddress` as "array
result". `ArrayStore` and `ArrayElementAddress` still need an explicit element
shape so codegen stops classifying pointer-valued elements as records from
`TypeCategory` alone.

## Remaining flat trait consumers

The sema-owned construction traits
(`__is_constructible`, `__is_trivially_constructible`, and
`__is_nothrow_constructible`) answer exact matches, supported scalar and
reference conversions, same-class by-value arguments, publicly derived by-value
arguments whose base publishes a usable public copy or move constructor,
unrelated class arguments with exactly one viable non-explicit public converting
constructor, and omitted default arguments from published constructor schemas.
Direct conversion operators rank by the standard conversion from their
result to the parameter; the best inaccessible or deleted operator makes the
conversion ill-formed, and explicit operators stay out of implicit argument
conversions. Operators declared on non-virtual bases participate in the same
ranking, while virtual or deferred bases, multiple or undecidable converting
candidates, derived bases whose copy/move facts are unpublished or inaccessible,
incomplete schemas, and unresolved canonical types still defer. Non-public constructor candidates
participate in canonical overload ranking, so an
inaccessible better match makes the queried construction ill-formed instead of
letting a worse public candidate decide. Deleted converting constructors are
published with parameter schemas for non-template classes, so a deleted better
match rejects construction. Primary and partial class-template instantiations
clone and substitute deleted general constructor parameters, including dependent
parameter types, so the selected specialization publishes rankable deleted
candidates.
Constructor schemas retain ellipsis and rank
extra arguments through the ellipsis conversion sequence, including class types.
Passing a class through `...` is conditionally supported, so constructibility
adds no copy/move requirement and the selected constructor's exception
specification decides the nothrow answer. Dependent extra arguments still defer.
Runtime constructor lowering still emits a fixed-arity signature and lacks
ellipsis promotions and ABI handling. General constructor overload resolution
therefore retains its previous arity restrictions; canonical trait support does
not enable runtime calls with extra arguments.
Inherited variadic constructors retain ellipsis in their candidate metadata, but
their synthesized base initializer forwards only named parameters. Runtime
forwarding of unnamed arguments remains unimplemented; the constructibility
regressions query the overloads without invoking those wrappers.
Constructor-template deduction participates in the constructibility traits
when every non-defaulted template parameter is deduced directly from a fixed
parameter and remaining variadic arguments are ranked through the ellipsis
conversion sequence, including class types. Constrained constructors and
non-direct dependent parameter patterns still defer. An unspecialized constructor
template is not published as an ordinary canonical constructor. Class-template
constructors whose owner arguments are already substituted are covered by the
new schemas.
The canonical nothrow query proves arithmetic literal defaults (including unary
signs) from a published trailing suffix and rejects omitted defaults whose call,
throw, new, resolved operator, member-access, subscript, ternary, or
initializer-list expression is known to throw by recursing through its operands
and elements. It also rejects a class-typed default initialized from a
numeric/bool literal when one canonical constructor matches exactly and is not
noexcept. Arithmetic/bool literal defaults bound to references and null pointer
literals bound to pointer defaults are also proven nothrow. Class-typed defaults
initialized by a constructor call with scalar literal arguments publish
nothrow or known-throwing facts from the unique canonical constructor candidate;
omitted nested defaults consume the nested constructor's published
nothrow/known-throwing facts. Canonical record facts publish
`NothrowDestructible`. Defaults initialized by a call to a known noexcept
function with scalar literal arguments are also proven nothrow. A nested
constructor call whose parameter is a class proves nothrow when one scalar
literal reaches it through the unique public non-explicit `noexcept` converting
constructor; constructors with user-provided struct parameters use the canonical
class fallback when the direct parameter import is unavailable. A known-throwing
scalar-to-class conversion produces a known-throwing default instead of
deferring. Deeper class conversions, omitted nested defaults without published
exception facts, non-literal call arguments, reference defaults requiring general
conversion analysis, and unresolved operator selections still need initialization
and exception facts; those shapes continue to defer until their canonical facts
are published.
Concepts using unsupported sema-owned traits must retain an explicit unknown outcome rather than treating
it as satisfaction or failure. Static member semantic identity must remain
canonical through any remaining flat-consumer migration.
One remaining by-value constructor-template gap: when a class-template specialization declares a
constructor template, its canonical record schema publishes no implicit copy constructor, so both
constructibility traits and direct calls reject a valid copy from a different specialization:

```cpp
template<int N> struct Link {
	long long state;
	Link() : state(N) {}
	template<class U> Link(U from) : state(from.state + 1) {}
};

static_assert(__is_constructible(Link<1>, Link<0>&&)); // false in FlashCpp, true in clang
int main() {
	Link<0> a;
	Link<1> b(a); // NoMatchingConstructor#1508 in FlashCpp, accepted by clang
}
```

`__is_constructible(Link<1>, Link<0>&)` likewise returns `false` in FlashCpp while clang-cl and
clang++ `-std=c++20` report `true`; the direct-call failure reproduces both with and without a
source-template viability gate, and adding an explicit copy constructor to `Link` fixes both.
The deduced by-value copy-viability walk sees only the source's constructor template, which
repeats the same class and terminates as non-viable on the active-class cycle guard; publishing
implicit copy/move constructors in canonical schemas for those specializations is pending, and no
failing regression pins this case.

Another remaining by-value constructor-template gap affects non-direct initialization contexts:
copy-initialization and member initializers through `template<class U> Q(U)` silently accept a
volatile source that deduction strips to a non-volatile by-value parameter:

```cpp
struct Base {};
struct Q {
	Q() {}
	template<class U> Q(U) {}
};

struct Holder {
	Q q;
	Holder(volatile Base&& b) : q(static_cast<volatile Base&&>(b)) {}
};

int main() {
	volatile Base vb;
	Q q = static_cast<volatile Base&&>(vb);
	Holder h(static_cast<volatile Base&&>(vb));
	(void)q;
	(void)h;
	return 0;
}
```

clang-cl and clang++ `-std=c++20` reject both initializations because initializing the deduced
`Base` parameter from a volatile `Base` rvalue requires a copy constructor able to bind volatile,
while FlashCpp compiles this file cleanly. Analogous `new Q(static_cast<volatile Base&&>(vb))`
and `return Q(static_cast<volatile Base&&>(b));` paths fail late in IR conversion
(`Published new-expression constructor template could not be materialized` and
`Sema-normalized constructor call is missing a resolved constructor`) rather than being diagnosed
by the canonical viability gate. Direct constructor calls reject the same source with
`NoMatchingConstructor#1508`. Extending the canonical deduced-parameter check to those
initialization contexts is pending; no failing regression pins this case.

## Production speculative parsing is not yet integrated with frontend scratch transactions
`decltype` default-template-argument reparses, including one re-entered from semantic analysis's
pending-root pass, and speculative constant-expression probes issued by `ExpressionSubstitutor` with an
active `FrontendContext` commit or roll back through `FrontendScratchTransaction`. The probe transaction
stays open across constant-expression evaluation and the pending-root normalization that evaluation
triggers: a failed probe rolls back its expression results, syntax handles, slot projections, dependent
facts and instantiated AST roots, and nested probe commits stay provisional until the enclosing probe
commits. Pending roots consumed by a drain inside a probe are journaled on the parser checkpoint,
restored before AST truncation on rollback and propagated to the parent checkpoint on a nested commit so
an outer rollback still restores them. Explicit pending-root drains reached through
`ExpressionSubstitutor::substituteFunctionCallImpl` run inside one `FrontendScratchTransaction` spanning
the drain, with the same context-less fallback as the constexpr probe helper.

Remaining speculative paths outside `FrontendScratchTransaction` need explicit retirement:
canonical-shape probes using `CanonicalTypeTransaction`, other substitution/partial-specialization and
overload-resolution/SFINAE probes outside the covered constexpr paths, and EH/throw-catch paths.
Member-template deduced and explicit candidate deduction, constraint evaluation, trailing-return
SFINAE reparses, default-template-argument processing, CTAD deduction-guide/constructor attempts, and
semantic member operator[]/binary-operator selection probe candidates inside rolled-back scratch
transactions and replay only the selected candidate's materialization, plus the selected lazy receiver
target for operator[]; nested commits remain provisional until the enclosing boundary commits. Failed,
ambiguous, and losing candidates leave no candidate-local AST roots, declarations, types, canonical
records, semantic results, or diagnostics. Default-template-argument reparses open scratch transactions so failed parses
roll back candidate-local state. Hard-use `typename` and non-type defaults whose reparse materializes a
new publication root record a Parser-owned replay request instead of committing the enclosing probe;
the probe transaction still rolls back, and the standard-required class-instantiation publication is
replayed once after the outermost transaction closes. Replay requests belong to the transaction segment
that recorded them, so discarding a selected member-template owner only removes probe-local entries and
never erases an enclosing call's pending publication. Saved parameter and argument copies sanitize
dependent AST pointers, injected-class declarations and typed identities, and later defaults in the same
owner chain refresh their prefix arguments from already replayed earlier defaults before reparsing.
Reparses that only resolve existing declarations or create no new root leave no replay request behind.
A failed replay throws `InternalError` instead of being ignored; a destructor-driven rollback defers
replay until the next transaction or parser drain boundary so replay cannot throw out of the `noexcept`
destructor.
Conversion-function
signature probes instantiate every candidate in a rolled-back scratch transaction and commit only the
selected signature or definition. Lazy-member materialization reached inside an enclosing scratch
transaction now rolls back its lazy-member registry entries, ODR-use marks and cached signatures,
template-registry instantiation and outer-binding entries, parsed bodies, pending roots, member
attachments, vtable state, semantic results and diagnostics with that transaction. The process-global
`gLazyMemberResolver` cache; the remaining `gTemplateRegistry` maps (`templates_`,
`template_parameters_`, `specializations_`, `specialization_patterns_`,
`class_template_specialization_patterns_`, `failed_instantiations_`, `out_of_line_variables_`,
`out_of_line_members_`, `out_of_line_nested_classes_`, `alias_templates_`, `variable_templates_`,
`variable_template_specializations_`, `deduction_guides_`, `instantiation_to_pattern_`, and pattern
metadata such as `class_template_names_`, `pattern_struct_names_`, `pattern_to_base_name_`, and
`partial_pattern_type_infos_`); and the lazy-class/static-member/type-alias registries are still not
journaled by frontend scratch transactions. Rolled-back `TemplateRegistry` instantiations are hidden
with tombstones rather than erased because the ratcheted flat-template-storage inventory permits no
per-key raw-map erase site; those keys remain allocated in the process-global map until `clear()`.
The semantic expression result arena in `FrontendContext`
is journaled in `FrontendScratchTransaction`: records are truncated to the mark on rollback, and the
journaled syntax-handle bridge and slot projections are restored before `ExprId` values are reused;
binary-operation facts use the same count-based mark. When a handle rewrite retires an existing record,
facts erased from that record are not snapshot-restored by rollback; only newly published facts are
covered by `eraseAfter`.

A live `Parser` binds one append-only root publication journal to its `FrontendContext`: transactions
restore lexer/token state, top-level roots and instantiated tags, pending-root additions and
discarded-root handles before global AST storage truncates. Front insertions requested during a
transaction are journaled on the open checkpoint and spliced into the top-level roots only when the
outermost transaction commits, transferring to the parent checkpoint on a provisional nested commit;
pre-checkpoint root erasure still fails closed, and pending-root drains journal the consumed roots on
the open checkpoint instead of failing. Token saves record the open checkpoint's deferred-front-root
count and checkpoint identity, so restoring a token position removes deferred roots, instantiation keys,
and pending-root entries only when that same publication checkpoint is still open; restoring a token
saved inside a committed nested checkpoint does not pop roots transferred to its parent. Semantic-analysis
codegen-ready class entities, `StructTypeInfo` participation/readiness snapshots, ODR-use special-member
records/keys, cast-info table entries, and pointer-keyed query caches written during a transaction are
journaled and rolled back; transaction-written query keys are invalidated even when the AST node survives
rollback, so stale values are recomputed. Normalization markers for discarded AST nodes are swept after
arena truncation, while markers for surviving nodes stay in place. Pending receiver-call and copy-init
annotation lists restore their pre-transaction snapshots and drop entries whose call or `owning_function`
AST nodes were truncated. The checkpoint restores the
member-function and struct parse-context stack tails, the
class-template pack and lambda-capture stack tails, pending explicit template arguments, the current
function/linkage and the last calling convention; commit requires them to return to the checkpoint, and
the guards pop only frames they pushed after rollback truncation. Qualified-identifier dependent-name and
template-argument rewrites are snapshotted per transaction segment and restored with rollback. AST
declaration owners snapshot their outer template parameter names, copied `TemplateArgInfo` arguments and
environment snapshot before `set_outer_template_bindings` rewrites them; `StructDeclarationNode` owners
snapshot the whole declaration before member, base, nested-class, body-state or identity rewrites;
`FunctionDeclarationNode` owners snapshot parameters, referenced declaration metadata, definition, lookup
context, mangled name, NTTP arguments, body state and flags; constructor and destructor declaration
owners snapshot parameters, initializers, definitions, owning types, template and body metadata, flags,
mangled names and lazy registry keys; standalone `DeclarationNode`, `EnumDeclarationNode` and
`TypedefDeclarationNode` owners snapshot declaration, array, alignment, name, scope, enumerator,
underlying-type and identity rewrites; namespace declaration owners journal their appended declaration
count. Mutable expression and statement owners share a type-erased snapshot journal for `IdentifierNode`,
`BlockNode`, `InitializerListNode`, `TemplateParameterNode`, `CallExprNode`, `ConstructorCallNode`,
`RangedForStatementNode`, `TryStatementNode`, `BinaryOperatorNode`, `UnaryOperatorNode` and
`IfStatementNode`, restored and released before AST truncation. Template function and class declaration
owners snapshot parameters, declaration IDs and deferred bodies; template alias and variable declarations
snapshot bounds, replay metadata and declaration IDs; standalone variable declarations snapshot their
initializer, storage/linkage/constexpr flags and outer bindings; friend declarations snapshot class,
template, function, type and declaration identity fields. `TypeSpecifierNode` owners snapshot the whole
type shape before size, cv/pointer/array, declarator, specialization, dependent-name, member-class or
identity rewrites, and its direct mutators and non-const view accessors journal the type or owning node
before mutation. All allow-listed AST owner classes expose their mutations through journaled accessors,
and the direct-write audit finds no unjournaled mutators among them. `TypeInfo` rows reached through the
mutable accessor/mutator API are snapshotted and restored with their cold records, and legacy AST nodes
allocated after the mark are truncated.

Diagnostic text and note backing storage is still retained for borrowed engine-lifetime diagnostic views;
reclaiming speculative payloads requires a bounded lifetime contract for those views, and record rollback
alone cannot release that storage safely.

Namespace and legacy type registries remain process-global, while symbol journals are enlisted per
`FrontendContext`. Ordinary writes from another context are not isolated: rolling back the owning context
can undo global registry writes whose symbol-table writes belong to another. Keep publication work within
one context until registry ownership or journal enlistment moves to a shared coordinator.

## Bound symbol tables cannot publish independent scope topologies

All tables bound to one `FrontendContext` share its scope ID sequence and cursor.
If one table creates scopes, another table still at the root cannot append its
own topology: its next local scope ID conflicts with the context arena. Keep one
scope-producing table per context until scopes and cursors have independent
ownership.

## Member-function-pointer lowering: remaining conversion and dispatch gaps

`int (S::*p)() = &S::f;` materializes a runtime member-function pointer. The
64-bit member-pointer object is the callee's code address when the address needs
no `this` adjustment and no virtual dispatch. An address that needs either sets
the sign bit as a descriptor tag; the remaining bits name a read-only
`{target, this_adjustment, flags}` record emitted once per (function,
adjustment). `target` is the callee's code address for a direct call or the
declaring class's vtable byte offset for a virtual member, `this_adjustment` is
the published non-virtual base offset from the member-pointer owner to the
declaring class, and `flags` selects vtable dispatch. Descriptor symbols have
vague linkage, so equal member pointers compare equal and cross-TU definitions
merge. Structural NTTP identity for virtual member functions is canonical.

`obj.*p` and `ptr->*p` lower as follows. A value without the tag bit is called
directly after the existing object-to-member-pointer-owner adjustment. A tagged
value clears the tag, loads the record, adjusts `this` from the member-pointer
owner to the declaring class, and then either calls `target` directly or loads
the function from the declaring class's vtable slot. Address-of computes the
adjustment from sema's canonical target member-pointer owner and
`tryFindPublishedDerivedBaseOffset`; no spelling is consulted.
`tests/test_member_function_pointer_base_adjustment_ret0.cpp` exercises a
non-primary base with distinct primary/secondary values,
`tests/test_member_function_pointer_virtual_ret0.cpp` exercises virtual
address-of and override dispatch, and
`tests/test_member_function_pointer_storage_and_null_ret0.cpp` covers the
single-inheritance, local/aggregate storage, and null controls.

The following remain unsupported and are rejected or left unresolved:

- Converting an existing member-function-pointer **value** from a base owner to
  a derived owner cannot add the new `this` adjustment: the conversion copies the
  existing raw address or descriptor. Only a direct address-of in the converted
  target context publishes the adjustment. A runtime conversion needs a
  dispatching table lookup or a copied `{target, adjustment}` pair instead of a
  single deduplicated descriptor symbol.
- Virtual dispatch through a member pointer whose declaring-class subobject is a
  secondary polymorphic base still needs the secondary-vtable slot, so a virtual
  member that appears only in a secondary vtable has a primary-vtable index of
  `-1` and fails closed when the descriptor is emitted.
- Namespace-scope aggregate initializers with a member-function-pointer member
  still zero-fill that member: constant evaluation publishes the canonical
  member identity, not a relocation origin, so no descriptor relocation is
  recorded. Direct namespace-scope member pointers and local aggregates use the
  descriptor representation.
- The descriptor tag is the value's sign bit, not the Itanium member-pointer low
  bit. A tagged member pointer is therefore not interchangeable with one
  produced by another Itanium-ABI compiler: such a value would be read as a raw
  code address or as a foreign encoding.
- Some member-template address overload shapes can still route instantiation
  through a parser-owned root. `ensureMemberFunctionAddressMaterialized` logs a
  warning and leaves the address unresolved in that case rather than failing
  the translation unit, so the old uninitialized-slot behavior can still appear
  there.

## typeid results cannot be bound to a type_info reference

`const void* p = typeid(T);` works, but binding the result to a reference such
as `const std::type_info& info = typeid(int);` makes the reference denote the
pointer variable instead of the pointed-to object. A later `info.name()` call
passes the address of that stack slot to the member function. Use the pointer
form until reference binding of the typeid result is fixed.

## Some member-pointer spellings lose type identity before RTTI emission

For `template<class T> struct Owner { struct Inner {}; };`, a member-pointer
alias written as `using P = int OwnerAlias::Inner::*;` with
`using OwnerAlias = Owner<int>;` can fail with `member-pointer substitution has
no published owner identity`. The direct type-id `int Owner<int>::Inner::*`
can reach `typeid` with only the identity of `int`. Introduce
`using InnerType = OwnerAlias::Inner;` and use `int InnerType::*` to bind the
nested class specialization.

An alias such as `using M = int (OwnerAlias::*)(); using P = M*;` can also
drop the outer pointer in `typeid(P)`. The parenthesized declarator
`int (OwnerAlias::**)()` preserves it.

## Offset-zero data-member-pointer alias casts fold to the null sentinel

Direct initialization from the address form works for a data-member-pointer
alias: `using PM = int C::*; PM p = &C::first;` with `first` at offset zero keeps
a non-null pointer-to-member. The explicit cast spellings do not. Both
`PM p = static_cast<PM>(&C::first);` and the functional form
`PM p = PM(&C::first);` produce the all-bits-one null sentinel, so `p == nullptr`
is true even though `&C::first` designates a valid member. A nonzero-offset
member and a direct `int C::*p = static_cast<int C::*>(&C::first);` are
unaffected. The alias target specifier arrives with the flat terminal category,
one runtime pointer level, and its class owner rather than the
`MemberObjectPointer` category, so the cast does not take the same-type path and
the offset-zero value is reclassified as null. Making the flat alias shape reach
the explicit-cast lowering as a member-object pointer is the remaining fix.

## Namespace-scope polymorphic objects with virtual bases

A namespace-scope object of a class with non-virtual bases receives a static
vptr relocation for its primary vtable and one for every direct polymorphic
base, so direct as well as reference and pointer virtual calls dispatch through
each base. Objects with virtual bases still keep an all-zero image because
virtual-base vptr and offset-table initialization is not performed, so virtual
calls through a virtual base remain unusable.

## Dependent member-pointer owners the shared nested-name-specifier parse cannot resolve

Member-pointer owners parse through one nested-name-specifier block, which
also resolves a `decltype-specifier ::` component from its deduced class and
stamps a template-id component's dependent specialization identity. Two
dependent spellings still cannot name an owner:

- `decltype-specifier ::` needs a concrete, published deduced type. A dependent
  operand such as `template<class T> int read(T& object, int decltype(object)::*member)`
  is rejected while the nested-name-specifier is built and reports `Expected
  identifier token`. The next change is to retain a dependent owner record on
  `MemberPointerOwnerParse` and resolve it during substitution.
- A dependent qualified member-template owner parses in a parameter
  (`Outer<T>::template Inner<U>::*`), but a `object.*member` access through that
  parameter still reports `InvalidDataMemberPointerOperand` because the owner is
  not substituted before the operand check. The same owner in a namespace-scope
  variable template is claimed by the out-of-line member-definition probe and
  reports `Expected type specifier`.

## Static-member template initializer replay still handles unresolved lookups

All four static-member initializer sites (in-class primary and partial
specialization, out-of-line clones in
`Parser_Templates_Inst_ClassTemplate.cpp`, and the lazy clone in
`Parser_Templates_Lazy.cpp`) attempt structural AST substitution before lexer
replay and then classify the structural result as bound, deferred, or an error.
A bound result is accepted without replay, including a bound indirect call whose
callee has no direct `FunctionDeclarationNode`. A genuinely deferred result
keeps replay available for the definition-context lookup state, the pack-aware
`Parser::ReplayTemplateBindings` bindings, and point-of-instantiation
completion. A conclusive lookup failure on a complete class owner reports
`UndeclaredQualifiedIdentifier` (or `AmbiguousQualifiedLookup` for an ambiguous
member) through the normal diagnostic path instead of being replayed into a
generic non-constant initializer diagnostic. A member template is resolved by its
full qualified name first; a template that merely shares the terminal simple name
keeps the result deferred instead of marking it bound.

Replay remains for dependent unqualified calls needing definition-context lookup
and for qualified members with no resolvable published declaration. A member
template published under the owner's canonical identity, directly or through a
published base, binds structurally even when the owner's layout is incomplete.
Qualified result classification performs ordinary member lookup (including base
classes) rather than inferring the outcome from class layout completeness alone.
A rebound dependent record is retired only after the terminal member lookup is
conclusive and its namespace is directly resolvable; otherwise the record stays
for a later substitution pass.

Point-of-instantiation lookup for dependent unqualified calls includes
namespace-scope declarations from the argument types' associated namespaces, not
only hidden friends, so ADL-only callees declared after the template are found
and the selected function is stamped onto the substituted static-member
initializer. The `NotYetAnalyzed` guard remains fail-closed for calls with no
viable candidate; unresolved qualified-owner deferral is unchanged.

## Template instantiation recursion has very high per-level stack cost

The recursive base-class instantiation path
(`try_instantiate_class_template` → `materializeTemplateInstantiationForLookup`
→ `instantiate_and_register_base_template`, plus the substitution machinery it
calls) consumes roughly 400KB of stack per inheritance level in `-O0` builds,
because the substitution functions keep many inline-storage locals on the stack.
A `Chain<39>`-style test needs ~17-20MB, which is why
`ensureMinimumProcessStackSize()` raises the Linux soft `RLIMIT_STACK` to 64MB
(src/FlashCppMain.cpp). The existing depth guard
(`kMaxTemplateInstantiationNestingDepth = 128`) only counts nesting levels and
cannot fire before the process stack is exhausted, so a chain roughly three to
four times deeper than `Chain<39>` would still overflow. Slimming the fat frames
(inline-storage locals in `substituteTemplateParametersWithState`,
`instantiate_and_register_base_template`) or converting fatal exhaustion into a
clean diagnostic would remove this ceiling.

## Current `<any>` / `<deque>` integration stops
Both `tests/test_std_any.cpp` and `tests/test_std_deque.cpp` fail: they first report that all template
overloads for `_Seek_to` failed, followed by codegen diagnostics in the MSVC `view_interface`
implementation because `operator==` is unavailable. These are generic constrained iterator/member lookup
and operator-materialization gaps; the compiler does not special-case those library names. Fixing them
needs the generic constrained lookup and operator materialization paths, not header-specific handling.

## constexpr template operator calls crash during evaluation
A `static_assert` over a constexpr call chain through a class template's `constexpr operator+` and a
constexpr function template taking the operator result by value fails with
`Fatal error: Bad optional access`. The fault is in constant evaluation of the rewritten template call,
not in `decltype` or type publication, so this is unrelated to declaration-facing operator result
publication.

## Non-standard layout/constexpr acceptance gaps tracked as compatibility tests
These tests are intentionally kept in compatibility form so the current FlashCpp
suite stays green, even though they are not strictly standard-conforming under a
pedantic C++20 compiler.

- `tests/test_constexpr_offsetof_nested_ret0.cpp`
- `tests/test_constexpr_offsetof_ret0.cpp`
- `tests/test_identifier_binding_constexpr_function_call_member_access_prefers_static_member_function_ret42.cpp`
- `tests/test_infer_expr_type_expansion_ret0.cpp`
- `tests/test_no_unique_address_empty_member_same_type_overlap_ret0.cpp`
- `tests/test_outofline_nested_pack_ret0.cpp`
- `tests/test_outofline_nested_union_ret0.cpp`
- `tests/test_sizeof_offsetof.cpp`

## Constexpr evaluation does not yet expose standard semantic outcomes
The constant-expression pipeline still reports most unsuccessful evaluations as
one generic evaluator failure. It does not consistently distinguish these C++20
outcomes:

- the expression is still dependent and must be checked after substitution;
- substitution produced an ill-formed expression that requires a diagnostic;
- the expression is well-formed but is not a constant expression;
- the expression is a valid constant expression that the evaluator does not yet
  implement.

Template static-member normalization therefore still has phase-specific recovery.
`tryEarlyNormalizeTemplateStaticMemberInitializer(...)` returns no normalized
initializer for a generic evaluation failure, while `UnresolvedSizeofPolicy`
only makes unresolved/incomplete `sizeof(type-id)` a hard error during the final
retry for `constexpr` static members. C++20 validity is not determined by that
declaration flag or retry phase: a non-dependent invalid `sizeof` operand is
ill-formed whenever the specialization requires it.

The compatibility boundary is exercised by dependent NTTPs, recursive static
members, hidden-friend calls, and nested constexpr member/helper access, including:

- `tests/test_function_template_dependent_identifier_nttp_ret0.cpp`
- `tests/test_template_recursive_static_constexpr_member_ret0.cpp`
- `tests/test_template_static_constexpr_dependent_hidden_friend_ret0.cpp`
- `tests/test_template_static_member_initializer_helper_member_access_ret42.cpp`
- `tests/test_template_static_member_initializer_nested_constexpr_member_call_ret42.cpp`
- `tests/test_template_static_member_initializer_nested_helper_access_ret42.cpp`

These tests pass through the current staged replay/substitution/evaluation
pipeline, but a blanket conversion of every unsuccessful early evaluation into a
diagnostic regresses them. The long-term fix is a structured evaluation result,
standard point-of-instantiation checking for dependent expressions, and complete
constexpr call/member-access evaluation. Invalid semantic states should then
produce `CompileError`; missing canonical compiler metadata should produce
`InternalError`; unsupported evaluator coverage must not be accepted as either a
constant value or an ill-formed program.

## SysV x87 aggregate return gap

Concrete SysV aggregate returns plan `direct` vs `indirect` from canonical layout
classification during IR generation, including single-eightbyte SSE-only values
such as `struct { float; }` / `struct { double; }` that must use XMM0 rather than
the legacy integer return path. Aggregates larger than two eightbytes, and ≤16-byte
MEMORY-class values such as unaligned packed aggregates, select a hidden return
slot. Incomplete or placeholder return types are `dependent` and must not be
treated as direct; concrete function/call IR requires a resolved plan and surfaces
missing canonical metadata as `InternalError`.

Aggregate returns containing `long double` remain on the legacy path. Their SysV
result classification uses the X87/X87UP classes (`%st0` / paired X87UP), which the
current backend return-register abstraction cannot represent yet. Aggregate
parameters containing `long double` are still classified as MEMORY as required.

This gap is specific to `long double` (not `float`/`double` SSE aggregates). Closing
it is blocked on broader `long double` codegen support. LLP64 sizing and literals consistently use the
Microsoft x64 64-bit `double` representation, including
bit-preserving builtin bit-casts, but direct `long double` floating comparisons
still have an LLP64 lowering discrepancy. LP64 has type identity and some
constexpr/overload/builtin coverage, but no real x87 load/store/`%st0` emission
path. Do not paper over return ABI with size guesses or INTEGER
fallbacks; wait until `long double` lowering can emit the SysV x87 convention.

`long double` is not a usable type today, and that constrains how it may be used
elsewhere. The collapsing is the general model rather than a constant-expression
corner case: `sizeof(long double) == sizeof(double)` on every target, locked in
by `tests/test_windows_long_double_abi_bit_cast_ret0.cpp`, which also runs and
passes in the Linux suite. Ordinary runtime arithmetic is wrong:
`long double a = 3.0L, b = 4.0L; a + b == 7.0L` evaluates false. A
`long double` here is the `double` representation under a distinct name that the
backend cannot compute with. This also blocks reading or writing a `long double`
value through a data-member pointer, although the member-pointer offset itself
round-trips and compares normally.

Consequences for other work: a trait regression must not assert a `long double`
property as if it exercised the x87 type, because every such property is
insensitive to the collapsing and merely restates the `double` answer. Keep
floating-point coverage on `float` and `double` and say why `long double` is
excluded. A type-level test that genuinely distinguishes the two, such as
`__is_same(long double, double)`, would pin the defect rather than hide it, and
is owed.

## Recursive class-template chains can overflow the native stack

A generated benchmark probe using a recursively specialized class template
whose static constant references `DepthValue<N - 1>::value` overflowed the
shipping Windows compiler stack at shallow logical depth. The crash recursed
through class-template materialization and expression substitution rather than
producing an implementation-limit diagnostic. The throughput corpus avoids
this construct; the query benchmark retains a separate 1,025-level logical
dependency probe. Architecture boundary 7 must move the real instantiation and
substitution path onto small arena-owned frames before this issue can be closed.

## Several constrained function templates in one translation unit mis-resolve

Overload resolution between two constrained function templates becomes
order-dependent once enough constrained templates coexist in a translation
unit. With one constrained overload and an unconstrained `...` fallback per
probe, adding an eighth or ninth constrained probe function makes an earlier
probe select its fallback, and swapping the declaration order of two
mutually-exclusive constrained overloads changes the selected candidate. The failure is independent of
canonical type work and not tied to which trait the constraint names. Concept
partial ordering and constraint-based tie-breaking need boundary-5 work;
until then a constrained-overload regression must stay within the
prose-verified probe count and pair each constrained overload with an
unconstrained fallback rather than with a second constrained overload.

## Same-named definitions in anonymous namespaces can be misreported as ambiguous

FlashCpp reports `AmbiguousQualifiedLookup` for valid same-spelled namespace-scope
definitions in nested anonymous namespace paths even when the fixture performs no
lookup of that name; Clang accepts the reduced case. Separate declaration handling
from ambiguity checks that traverse implicit anonymous-namespace using-directives.
A global-qualified `::name` is rejected the same way when an unnamed namespace
contributes a same-spelled name, so regressions put the same spelling in a named
namespace instead. The ABI fixture uses distinct names within a translation unit
until this lookup bug is fixed.

## Namespace data lowering edge cases

Unqualified assignment to a namespace-scope variable inside its own namespace
(`namespace n { int x; int f() { x = 1; } }`) currently fails code generation
with a zero-bit temporary; qualifying the name works. Same-spelled class
templates with out-of-line static data definitions in different namespaces
still collide through the legacy type registry, omitting one namespace's
symbol and aliasing runtime storage, and a static data member template
specialization whose address is first taken before its out-of-line definition
keeps zero-initialized storage. Non-constexpr namespace variable templates are
lowered into read-only storage, so writing to one faults at runtime. Qualified
value or address lookup of a nested class's `static constexpr` member inside a
named-scope unnamed namespace can resolve to a same-spelled static member from
a global unnamed namespace instead, and short-typed constexpr static members
can trigger a missed `int -> short` return conversion when odr-used through a
const reference. Out-of-line initializers for static data members of plain
nested classes inside class templates are dropped, leaving canonical symbols
zero-initialized with local ELF/COFF binding. When a member alias template of a
nested member class template has a target type referencing enclosing outer
template parameters (`Outer<T>::Inner<U>::Alias = Trait<T, U, V>`), constant
evaluation of `sizeof` through a template-template argument keeps dependent
outer arguments and zero-initializes the canonical data symbol. These are
storage/name-resolution issues outside mangling.

## Remaining Boundary 3B mangling paths

Supported coverage is recorded in
[MIGRATION_PROGRESS](MIGRATION_PROGRESS.md#boundary-3b-implemented-coverage).
Gate 1 remains open on these active gaps:

- Data symbols still keep compatibility spellings or `$hash` recovery for
  non-type arguments whose canonical value is floating, structural, or lacks
  an encodable address; for unpublished template-template arguments; and for
  owners or declared types that fail canonical publication. Currently
  unsupported instantiated member-template argument syntax fails closed during
  parsing instead of publishing a synthetic or reversed name.
- Legacy compatibility names for template instantiations hash numeric
  `StringHandle` values through `OrderedTemplateInstantiationIdentity::hash`,
  so interning an unrelated string changes the published `$hash` spelling.
  Migrating the compatibility hash to published declaration identity remains a
  Boundary 3B follow-up.
- Itanium free-function templates still fall back to `$hash` spellings for
  constrained parameters, static and trailing-return
  shapes, dependent `Box<T>`-style parameter or return types, non-null object,
  function, and member pointer template arguments, `auto` member-pointer values
  whose deduced type the front end currently discards, floating and
  class/structural non-type arguments, multiple parameter packs in one
  parameter list, wrapped pack expansions (`Ts*...`, `const Ts&...`), and
  reference non-type parameters (which the parser still rejects with
  `ReferenceNonTypeTemplateParameterUnsupported`). A pointer-to-array parameter
  with a dependent bound (`template<int N> f(int (*)[N])`) keeps the legacy
  `$hash` symbol because the pattern's signature cannot encode the bound
  symbolically; the instantiated signature resolves the concrete extent.
  Template-template arguments still fall back when a function parameter's
  dependent signature instantiates the parameter (`TT<int>*`) or expands a
  template-template pack (`TTs<int>...`, whose `DpT_IiE` form the signature
  encoder does not publish), or when an empty template-template parameter pack
  needs its `<template-param-decl>` prefix.
  A nested specialization of a specialization
  (`Box<int>::Nested`) still keeps the legacy symbol. Nominal arguments with no
  ABI-publishable name stay on the legacy symbol: a function-local class or
  enum, a typedef'd anonymous struct/enum, and a flat pointer-to-array type-id
  (`int (*)[3]`, which the abstract-declarator projection stores
  indistinguishably from `int* [3]`) all fail the encoder gate instead of
  publishing a synthetic or reversed name.
- Anonymous-namespace vtables for owners without an encodable canonical
  specialization still use compatibility names. A non-template class nested in
  a class-template specialization can also retain the enclosing `$hash` name.
  RTTI name recovery still uses compatibility spellings for local-scope owner
  chains and nested chains through a class-template owner when canonical owner
  import cannot encode them. A nested class whose concrete class-template owner
  is unavailable can therefore still omit that specialization's arguments.
  Nested enums are not yet published with declaration `EntityId`s, so their
  anonymous-namespace RTTI names stay on the compatibility path until enum
  declaration identity is available.
  Function-local Itanium guard variables are not emitted yet. The separate ELF
  string-literal path still publishes `.L.str.N` as global symbols, so equal
  counter values can collide across translation units. Private secondary
  vtables inherit any missing owner or specialization identity in the complete
  class's or base's primary vtable name. Internal linkage outside anonymous namespaces remains
  incomplete: `static` functions and namespace-scope `static` data definitions
  (including block-scope statics in those functions) are emitted with global or
  weak binding and can collide across translation units. COFF callable, vtable
  and RTTI symbols in anonymous namespaces still use external binding and
  compatibility spellings, so the anonymous-namespace type/member/vtable
  two-translation-unit regressions remain Linux-only (`run_all_tests.ps1`
  excludes them). A class with
  virtual bases in an anonymous namespace keeps the existing complete/base
  constructor split, so it also publishes the base-object `C2` symbol clang
  omits.
- A nested constructor with an in-class body inside a selected partial
  specialization is registered before semantic normalization and aborts code
  generation with `IR constructor root entered code generation before semantic
  normalization`. The implicit and defaulted forms tried here emit no symbol,
  so that constructor ABI has no working regression fixture yet.
- A nested destructor declared without an in-class body or deferred body
  position still reuses the pattern declaration. The Itanium encoder can lose
  the enclosing template arguments and collide across specializations. COFF
  retains the shared pattern owner by design.
- Itanium member function templates with non-type or template-template
  parameters, constraints, trailing returns, or operator names still use
  compatibility spelling. A missing concrete owner, a primary absent from
  the class layout, or a signature that still refers to an enclosing template
  parameter can also leave a `$hash` symbol. The separate explicit member
  specialization path does not yet share the instantiation encoder.
- Itanium class-template owners can retain legacy `$hash` spellings for
  pointer arguments with offsets, array or subobject addresses, static data
  members, and targets without a published ordinary namespace variable
  declaration. Explicit storage classes, const or non-arithmetic objects,
  floating and structural values also retain compatibility spellings.
  Dereferencing a pointer template argument in a constructor can still
  read a bad pointer at run time.
- Class-template null pointer arguments still need canonical support for
  deduced and packed parameters and pointers to class-template specializations.
  Dependent pointer destinations still need substitution for enclosing
  parameters, member and alias chains, and non-primitive type arguments.
  A nonterminal pack still leaves argument positions ambiguous in flat lists.
  Enclosing class records without a published primary ID still use registry
  names to recover parameters. Fully dependent owners without a resolved
  declaration cannot publish destination types until substitution.
  Itanium also needs non-builtin callback results and parameters.
- Class-template arguments that address static functions, variadic functions,
  or functions with non-builtin parameters can retain compatibility spellings.
  Qualified function addresses with multiple candidates still need selection
  against the declared pointer type. An unqualified overload set can still
  select the first lookup result. Callback arguments without a published
  target can still be rebound by name during template body replay.
- Itanium class-template arguments that point to members still need
  conversion-path identity for base-to-derived adjustments. Null arguments
  with non-builtin field or return types remain on compatibility paths.
  Other unsupported shapes include
  nested or specialized declaring classes, deduced or packed parameters,
  operators, and cv/ref-qualified, variadic or non-builtin-parameter methods.
  A missing member ordinal prevents encoding a non-null address.
- COFF class-template addresses still use compatibility paths for targets in
  anonymous namespaces, member pointers involving inheritance, virtual or
  non-public methods, and callbacks with non-builtin results or parameters,
  qualifiers or `noexcept`. Null data-member pointers need published class
  properties and virtual-base layout to select the MSVC value.
- Out-of-line member definitions of a class template are sometimes not emitted
  (a constructor definition can be missing and the link fails), out-of-line
  definitions of a nested class fail to parse, and function-local classes still
  publish `$local$` spellings instead of clang's `_ZZmainE...` names.
- A floating non-type template parameter used in an expression aborts with
  `std::get: wrong index for variant` instead of falling back; the instantiating
  symbol itself still mangles through the legacy `$hash` path.
- A qualified free-function call through a using-directive into a nested
  namespace (`using namespace a; nested::use_owner(...)`) reports
  `UndeclaredQualifiedIdentifier`; the fully qualified spelling works.
- Using-directive lookup is not transitive for a *named* inner namespace:
  `namespace A { namespace C { struct T; } } namespace B { using namespace A; T t; }`
  does not resolve `T`, while the anonymous-namespace equivalent works because
  the anonymous namespace is registered as an inline child of its parent.
- A namespace-scope struct-typed variable referenced unqualified inside its own
  namespace fails in IR conversion (`object 'v' not found`), for example
  `namespace B { Struct s; int f() { return s.member; } }`; qualifying the
  reference (`B::s.member`) works.
- COFF constructor templates retain compatibility mangling for unsupported
  argument kinds, unrepresented pack boundaries, and unresolved canonical types.
  A caller with only out-of-line class-template constructor declarations can
  fail with `Lazy constructor ... has no definition or deferred body position`
  even when another translation unit explicitly instantiates the class.
- Class-local and function-local enums need ABI owner identities and exception
  descriptor names for typed matching.
- Infix converting assignment through a polymorphic class-template base can
  bypass virtual dispatch.
- Ordinary COFF member functions still need canonical access and virtuality
  facts in their function-class codes; the generic name encoder assumes public,
  non-virtual members.
- Virtual-base secondary slots use private adjustment thunks. Native `vtordisp`
  compatibility requires MSVC construction-time layout, and covariant returns
  need separate return-value adjustment.
- COFF vtable relocation resolution repeatedly scans the symbol table, which
  can slow compilation of deep polymorphic hierarchies.
- Class-specific allocation/deallocation lookup and aligned forms remain
  unimplemented.
- Member class templates still need selection among constrained prospective
  destructors. Deep alias chains can emit cleanup references without
  materializing destructor bodies.
- General Windows code generation can clobber nonvolatile registers across
  calls, including calls from native code.

## Some deferred alias targets still fail closed

Unresolved, non-type, and dependent alias target shapes still need canonical
publication before their owners can be encoded.

## Legacy flat instantiation keys conflate same-named member templates of different owners

`TemplateInstantiationKey` and `OrderedTemplateInstantiationIdentity` encode a
template-template argument as one interned spelling with no published
`TemplateDeclId` or enclosing specialization `TypeId`. A member template of a
class-template specialization reached through class-scope resolution is interned
under its generic owner path, for example `Outer::Alias`, instead of the
concrete instantiation spelling `Outer$hash::Alias`. Two such arguments from
different specializations therefore hash and compare equal in the flat
instantiation map, in the generated `$hash` name, and in variable-template
persistent-name lookup. Canonical selection cannot mask this: a request or
declaration that cannot publish a canonical identity leaves the flat entry
authoritative, and variable-template storage-name lookup runs before any
canonical specialization key is built. The same-named member templates of two
different enclosing specializations can therefore reuse one instantiation or
storage row and expose the wrong definition or value. Explicitly qualified
`Outer<int>::Alias` spellings carry the concrete owner name and are unaffected.

## Literal template-id spellings in a template-owned owner path fail closed

`tryResolvePublishedTemplateArgumentIdentity` splits owner components on `::`
without balancing angle brackets, so a spelling such as
`Outer<ns::kValue>::Alias` is split inside the template argument. No existing
string-level splitter balances angle brackets; the balanced helpers work on
lexer tokens and are not available to this spelling-only resolver. Owner
components are matched against published `TypeInfo` names such as `Outer$hash`,
and a literal `Outer<ns::kValue>` is not a registered name, so the shape fails
closed even when the split is balanced.

## Legacy semantic tables still use raw pointers

Legacy sema, parser, and codegen tables still have pointer-keyed state.
Template-pattern access checks use a journaled bit on the function declaration
because pattern bodies do not publish a `TemplateDeclId` or `EntityId`.
Same-type constructor selection consumers without published initializer results
still use separate selection helpers. The architecture inventory
`tests/architecture/check_const_void_key_tables.py` tracks pointer-keyed sites.

## Global return constructor selection still probes local types by name

`return global_struct_object;` calls the user-defined copy constructor, and
`tests/test_global_struct_return_copy_ctor_ret0.cpp` protects that behavior.
Sema publishes the selected same-type constructor on the return expression,
and lowering consumes that cast instead of deciding identity or re-selecting an
overload. The remaining bridge is sema's `lookupLocalType(nameHandle())` probe:
it still distinguishes a non-local named object by name rather than by a
resolved declaration identity. Replace that probe with published `EntityId` or
`DeclId` lookup state when Boundary 5 extends persistent scopes to ordinary
namespace-scope variables.

## Namespace-scope initializer copy and redundant new-expression copy

A namespace-scope `Payload global_copy = global_source;` does not call the
user-defined copy constructor and leaves the copy zero-initialized. A
same-type prvalue new-expression such as `new Payload(Payload(21))` performs one
redundant copy. Both behaviors remain open; the reduced regression uses other cases and does not pin either.

## Extra implicit constructors for class-template objects

On ELF, default-initializing an empty class-template specialization with a
member-function pointer argument emits a synthetic trivial constructor.
Clang omits it. The difference occurs when an object is constructed, unlike
the unused-specialization case on Windows.

A class-template specialization that enters COFF codegen emits a synthetic
trivial constructor such as `??0?$Box@_K@...` even when no object is constructed;
Clang does not. The ELF path and the Linux build with MSVC-style names do not
show the extra defined symbol. The plain-owner special-member corpus therefore
uses only non-template controls; template-specialization spelling is covered by
the plain-owner and specialization corpora.

## ELF class RTTI fails closed on unpublished canonical identity

ELF `typeid`, `dynamic_cast`, and vtable emission fail closed when a class has
no published canonical identity. A user-defined constructor in a class-template specialization
can still trigger a codegen bad cast on RTTI-adjacent shapes; the
reduced regression avoids that shape.

## ELF catch clauses do not match enum operands

A `catch (SomeEnum)` does not match a thrown enum on the ELF path; the exception
falls through to `catch (...)`. The throw-operand regression uses a catch-all
guard on ELF and a typed enum catch on MSVC. Enum catch matching needs a separate
EH-table fix.

## Function-template declaration identities still have gaps

Calling a static function-template explicit specialization lowers to garbage on
both ABIs, although its COFF symbol mangles correctly; the regression pins the
symbol without calling it. Explicit member operator calls with template
arguments do not parse, and calls to explicit specializations of member operator
templates still bind to the primary body. Pointer, member-pointer, floating,
and structural non-type values still need canonical COFF function-template
mangling beyond the supported nullptr cases. Null `auto` member-pointer arguments
still need canonical deduced types. Null data-member-pointer arguments with
unpublished owner facts, including incomplete owners, remain unsupported.
Non-null pointer and structural values stay fail-closed until their ABI encoders
consume the published identities.

Rewritten candidates that need a member `operator<=>` template or a
template-owned comparison operator still stay unsupported and fail closed;
ranking those belongs to architecture boundary 5's shared overload engine.
Legacy behavior-preserving over-permission remains: all six operators are
rewritten from any concrete `<=>`, including a user-provided one. In conforming
C++20, [over.match.oper]/3.4.1 offers rewritten `<=>` candidates only for
relational operators, equality rewrites come from `==`
([over.match.oper]/3.4.3-3.4.4), and [class.compare.default]/5 implicitly
declares `==` only for a *defaulted* `<=>`; the corpus relies on the over-permission.
Candidate ranking is also approximate: non-rewritten candidates always win via
`has_resolved_operator_overload()`, and the reversed `<=>` candidate is only
tried when the normal one has no match. [over.match.oper]/6 forms one combined
candidate set, and [over.match.best]/2.1 ranks implicit conversion sequences
before the /2.8-/2.9 rewritten/synthesized tie-breakers, so a rewritten or
reversed candidate with a strictly better conversion sequence should win.
Both deviations stay unchanged here; the real fix belongs to boundary 5's
shared overload engine.

## Standard-header comparison-category statics are uninitialized

`tests/std/test_std_compare_ret42.cpp` returns 52 instead of 42 both before and
after the boundary-4 rewrite work: `std::strong_ordering::less/greater` are
uninitialized static members, so the `less`, `greater`, and `!=` bits are
missing. Replacing those statics with direct constructors makes it return 42.
This is pre-existing and is not fixed here.

## COFF RTTI and EH still have legacy symbol spellings

Some COFF RTTI symbol producers still use legacy class spellings for qualified
vftables and the base and hierarchy descriptors. Long symbols hash those
existing spellings. Class exception metadata still uses FlashCpp-private
labels. Native symbol parity for these cases requires updating the producers.

## Remaining implicitly deleted copy gaps

Subobject deletion marks synthesized implicit copies deleted, so the common
ill-formed copies are diagnosed: direct-initialization, copy-initialization such
as `Outer copy = source;`, and `throw source` all report
`DeletedCopyConstructor` (#1316), whether the deleted copy comes from a base or
from a data member. Two cases are still accepted where clang 18 and g++ 13 reject
the program. A user-declared move-assignment operator suppresses the implicit
copy ([class.copy.ctor]/7), but FlashCpp reports
`__is_constructible(MoveAssignOuter, const MoveAssignOuter&)` as true; the comment in
`tests/implicit_copy_ctor_cv_volatile_deleted_ret0.cpp` labels this case. When same-type selection has no
viable candidate at all, such as a
volatile-qualified throw operand, the ill-formed copy is not diagnosed either.
Modeling the move-assignment suppression and empty candidate sets as failures is
the remaining gap.

## Subobject copy access ignores friendship

`classifySubobjectCopy` treats a non-public copy constructor on a data member as
inaccessible from the enclosing class, and a protected copy as accessible only
through a base subobject. It does not model friendship: a member type that
declares `friend struct Holder;` with a private or protected copy constructor is
still classified as blocking, so FlashCpp reports
`__is_constructible(Holder, const Holder&)` as false while clang 18 and g++ 13
report true. The related protected-copy-through-member case has the same cause:
without friendship that copy really is inaccessible and the approximation agrees
with the native compilers, but a friend enclosing class is still misclassified.
Full access modeling is out of scope; the non-friend private and protected
member regressions pin the current approximation.

## Non-template preference only covers identical ABI parameter lists

When a non-template function and a function-template specialization are both
viable, `[over.match.best]` prefers the non-template. The parser's template-first
call path applies that preference only when the MSVC parameter-list encoding is
identical (`msvcFunctionParameterListIdentity` in
`Parser_Expr_PrimaryExpr.cpp`); other equal-rank ties still select the template.
Boundary 5's shared overload engine should carry ordinary-versus-template
candidate metadata and apply the tie-break during ranking, after which the
parser comparison can be deleted.

## Enum non-type template arguments break canonical identity when read

Instantiating a function template body that reads an enum non-type argument
still fails before code generation:

		enum PlainEnum : int { PlainA = 3 };
		template<PlainEnum E>
		int enum_nttp() { return static_cast<int>(E); }
		int main() { return enum_nttp<PlainA>(); }

FlashCpp reports `type identity has no canonical terminal and no opaque
discriminator` from `computeCanonicalTypeIdentityShape`. The mangled
specialization name itself is canonical; the failure is in the expression
identity used when substituting the enum value inside the body. The pinned
Itanium function-template corpus still instantiates the symbol, and
`tests/test_itanium_function_template_ids_ret0.cpp` keeps the enum body from
reading `E`, so this regression is unavoidable only in the body-substitution
path until the enum terminal publishes a canonical entity there.

## Modular build misses a unity-only normalization helper

The modular target fails to compile `src/Parser_Templates_Params.cpp`: the
lambda at line 4180 calls `normalizeClassIntegralArgument`, which is currently
defined only in `ParserTemplateClassShared.h` and reaches other translation
units through the unity include path. Fix it by making the shared helper
visible to that translation unit (direct include or a lower-level shared
header) and keep the modular `-std=c++20 -Wall -Wextra -Wshadow -Werror
-Wno-missing-braces` build green.
