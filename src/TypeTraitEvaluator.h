// TypeTraitEvaluator.h - Shared type trait evaluation logic
// This file provides a unified interface for evaluating type traits
// at both compile time (Parser.cpp) and code generation time (IrGenerator.h)

#pragma once

#include "AstNodeTypes.h"
#include "CanonicalTypeTraits.h"
#include "SymbolTable.h"
#include <optional>

// Shared helper functions for type checking in an isolated namespace
namespace TypeTraitEval {

// isArithmeticType and isFundamentalType are available as global constexpr
// helpers in AstNodeTypes_TypeSystem.h; the namespace declarations were removed
// to avoid ambiguity now that both are in scope.
bool isScalarType(TypeCategory cat, bool is_reference, size_t pointer_depth);
bool isIntegral(TypeCategory cat);
bool isFloatingPoint(TypeCategory cat);
// Signedness is decided from the canonical builtin; these project a flat category
// onto the builtin that decides it, for the compatibility path only.
bool isSigned(TypeCategory cat);
bool isUnsigned(TypeCategory cat);

} // namespace TypeTraitEval

// Shared helper: determine whether a struct/class is nothrow-destructible.
// Per C++20 [except.spec]/7 and [class.dtor]/3, an implicit/defaulted destructor
// is noexcept unless any direct base class or non-static data member type has a
// noexcept(false) destructor (recursively).  Explicit user-defined destructors
// use the is_noexcept() flag that was eagerly evaluated at parse time.
bool isStructNothrowDestructible(const StructTypeInfo* struct_info);
bool hasStructTrivialDestructor(const StructTypeInfo* struct_info);
bool hasStructVirtualDestructor(const StructTypeInfo* struct_info);

// Shared helpers: determine whether a struct/class is trivially copyable/trivial.
// These are sema-owned trait predicates reused by parser, constexpr evaluation,
// and codegen trait/deferred-implicit-member consumers.
bool isStructTriviallyCopyable(const StructTypeInfo* struct_info);
bool isStructTrivial(const StructTypeInfo* struct_info);
// Itanium C++ ABI call classification: a record is trivial for calls when its
// copy/move construction and destruction are trivial and it has no virtual
// functions or virtual bases. Non-trivial records are passed and returned
// indirectly, independent of their scalar size.
bool isStructTrivialForCalls(const StructTypeInfo* struct_info);

// Microsoft x64 (Win64) aggregate-return classification: a record is returned
// in RAX only when it has one of the scalar sizes 1, 2, 4, or 8 bytes and the
// record, bases, and members stay POD-like for the return ABI. The size check
// lives with the target ABI; this predicate owns the record facts.
bool isStructReturnedInWin64Registers(const StructTypeInfo* struct_info);

// Shared helper: determine whether a pseudo-destructor call expression is noexcept.
// Resolves the object's type via symbol lookup (handles template specializations)
// and falls back to getTypesByNameMap() lookup by type name token for non-template types.
// Scalar pseudo-destructor calls are always noexcept (no-ops).
bool isPseudoDestructorCallNoexcept(const PseudoDestructorCallNode& pseudo_dtor, const SymbolTable& symbols);

// True for the record-property trait families that the shared evaluator owns
// outright: the unary triviality and lifetime traits plus the binary
// assignability forms. Code generation delegates these to evaluateTypeTrait
// rather than keeping its own copies, so that a record rule has exactly one
// implementation to correct. The copies were not drifting when this was
// measured - they agreed with the shared evaluator cell for cell - but two
// copies of one rule means every correction has to be made twice and found
// twice. Keep this list exactly in step with the unary switch in
// evaluateTypeTrait and the binary driver in evaluateAssignableTrait; a kind
// listed here that the shared evaluator cannot answer would lower to a constant
// false, and a kind missing from it would silently keep its own implementation.
bool isRecordPropertyTraitOwnedBySharedEvaluator(TypeTraitKind kind);

// Main type trait evaluation functions
TypeTraitResult evaluateTypeTrait(
	TypeTraitKind kind,
	TypeIndex type_idx,
	bool is_reference,
	bool is_rvalue_reference,
	bool is_lvalue_reference,
	size_t pointer_depth,
	CVQualifier cv_qualifier,
	bool is_array,
	std::optional<size_t> array_size,
	const StructTypeInfo* struct_info);

TypeTraitResult evaluateTypeTrait(
	TypeTraitKind kind,
	const TypeSpecifierNode& type_spec,
	const StructTypeInfo* struct_info);

TypeTraitResult evaluateTypeTrait(const TypeTraitExprNode& trait_expr);

// True when any type-trait operand is still a template-dependent type, including
// leftover pack expansions that have not been expanded to TypeSpecifierNode yet.
bool typeTraitHasDependentOperands(const TypeTraitExprNode& trait_expr);
