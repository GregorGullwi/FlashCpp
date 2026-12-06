// ===== src/ParserTypes.h (header-only) =====

#pragma once
#include "AstNodeTypes.h"
#include <vector>
#include <optional>
#include <string_view>

namespace FlashCpp {

// Phase 4: Declaration context for unified parsing
// Specifies the context in which a declaration appears, which affects
// what forms are legal and how they're interpreted
enum class DeclarationContext {
	Auto,		   // Infer from current scope
	TopLevel,		  // Global/namespace scope
	BlockScope,		// Inside function body
	ClassMember,	 // Inside class/struct
	ForInit,		 // for(HERE; ...; ...)
	IfInit,			// if(HERE; condition)
	SwitchInit,		// switch(HERE; condition)
};

// Result of parsing a parameter list
struct ParsedParameterList {
	std::vector<ASTNode> parameters;
	bool is_variadic = false;
};

// Context flags for parsing function call arguments
struct FunctionArgumentContext {
	bool handle_pack_expansion = true;	   // Whether to handle ... after arguments
	bool collect_types = false;			// Whether to collect argument types for template deduction
	bool expand_simple_packs = false;	  // Whether to expand simple pack identifiers
	std::string_view callee_name = {};	   // Function name being called (for brace-init-list arg type inference)
	const FunctionDeclarationNode* callee_decl = nullptr;  // Resolved callee (used for member-call brace-init-list arg inference)
};

// Result of parsing function call arguments
struct ParsedFunctionArguments {
	ChunkedVector<ASTNode> args;						 // The parsed arguments
	std::vector<TypeSpecifierNode> arg_types;		  // Optional: argument types (for template deduction)
	bool success = false;							  // Whether parsing succeeded
	std::string error_message;						   // Error message if parsing failed
	std::optional<Token> error_token;				  // Token where error occurred

	static ParsedFunctionArguments make_success(ChunkedVector<ASTNode>&& arguments) {
		ParsedFunctionArguments result;
		result.args = std::move(arguments);
		result.success = true;
		return result;
	}

	static ParsedFunctionArguments make_success(ChunkedVector<ASTNode>&& arguments, std::vector<TypeSpecifierNode>&& types) {
		ParsedFunctionArguments result;
		result.args = std::move(arguments);
		result.arg_types = std::move(types);
		result.success = true;
		return result;
	}

	static ParsedFunctionArguments make_error(const std::string& msg, Token token) {
		ParsedFunctionArguments result;
		result.success = false;
		result.error_message = msg;
		result.error_token = token;
		return result;
	}
};

// Unified representation of what kind of function we're parsing
enum class FunctionKind {
	Free,		   // Global or namespace-scope function
	Member,			// Non-static member function
	StaticMember,	  // Static member function
	Constructor,	 // Constructor
	Destructor,		// Destructor
	Operator,		  // Operator overload (can be member or free)
	Conversion,		// Conversion operator (operator int())
	Lambda		   // Lambda expression (future)
};

// CV and ref qualifiers for member functions
struct MemberQualifiers {
	CVQualifier cv_qualifier = CVQualifier::None;
	ReferenceQualifier ref_qualifier = ReferenceQualifier::None;

	bool is_const() const { return hasCVQualifier(cv_qualifier, CVQualifier::Const); }
	bool is_volatile() const { return hasCVQualifier(cv_qualifier, CVQualifier::Volatile); }
	bool is_lvalue_ref() const { return ref_qualifier == ReferenceQualifier::LValueReference; }
	bool is_rvalue_ref() const { return ref_qualifier == ReferenceQualifier::RValueReference; }
};

// Specifier for mutually exclusive function definition modifiers (= 0, = default, = delete)
enum class DefinitionSpecifier : uint8_t {
	None,
	PureVirtual,	 // = 0
	Defaulted,	   // = default
	Deleted,		 // = delete
};

// Function specifiers (can appear after parameters)
struct FunctionSpecifiers {
	bool is_virtual = false;
	bool is_override = false;
	bool is_final = false;
	DefinitionSpecifier definition = DefinitionSpecifier::None;
	bool is_noexcept = false;
	bool has_trailing_requires_clause = false;
	std::optional<ExpressionHandle> noexcept_expr;  // For noexcept(expr)
	SourceLocation noexcept_keyword_location{};  // Location of the noexcept/throw keyword for diagnostics
	bool is_implicit = false;	  // Compiler-generated (implicit copy ctor, operator=, etc.)
	std::optional<std::string_view> asm_symbol_name;	 // GNU asm label suffix: __asm("symbol")

	bool is_pure_virtual() const { return definition == DefinitionSpecifier::PureVirtual; }
	bool is_defaulted() const { return definition == DefinitionSpecifier::Defaulted; }
	bool is_deleted() const { return definition == DefinitionSpecifier::Deleted; }
};

// Leading specifiers on struct/class members (before the declaration)
// Used for constructors, conversion operators, and member functions
enum MemberLeadingSpecifiers : uint8_t {
	MLS_None = 0,
	MLS_Constexpr = 1 << 0,
	MLS_Consteval = 1 << 1,
	MLS_Inline = 1 << 2,
	MLS_Explicit = 1 << 3,
	MLS_Virtual = 1 << 4,
	MLS_NoUniqueAddress = 1 << 5,
	MLS_NoReturn = 1 << 6,
};
inline MemberLeadingSpecifiers operator|(MemberLeadingSpecifiers a, MemberLeadingSpecifiers b) {
	return static_cast<MemberLeadingSpecifiers>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}
inline MemberLeadingSpecifiers& operator|=(MemberLeadingSpecifiers& a, MemberLeadingSpecifiers b) {
	return a = a | b;
}

// Constexpr/consteval/constinit are mutually exclusive per C++20 [dcl.constexpr]
enum class ConstexprSpecifier : uint8_t {
	None,
	Constexpr,
	Consteval,
	Constinit,
};

// Storage and linkage specifiers
struct StorageSpecifiers {
	StorageClass storage_class = StorageClass::None;
	ConstexprSpecifier constexpr_spec = ConstexprSpecifier::None;
	bool is_inline = false;
	bool is_thread_local = false;
	Linkage linkage = Linkage::None;
	CallingConvention calling_convention = CallingConvention::Default;

	bool is_static() const { return storage_class == StorageClass::Static; }
	bool is_extern() const { return storage_class == StorageClass::Extern; }
	bool is_constexpr() const { return constexpr_spec == ConstexprSpecifier::Constexpr; }
	bool is_consteval() const { return constexpr_spec == ConstexprSpecifier::Consteval; }
	bool is_constinit() const { return constexpr_spec == ConstexprSpecifier::Constinit; }
};

// Phase 1 Consolidation: Combined declaration specifiers for shared parsing
// Used by both parse_declaration_or_function_definition() and parse_variable_declaration()
// Combines attributes, storage class, and constexpr/constinit/consteval specifiers
struct DeclarationSpecifiers {
	// Storage class specifier (static, extern, register, mutable)
	StorageClass storage_class = StorageClass::None;
	bool is_thread_local = false;

	// CV-qualifiers are defining-type-specifiers in decl-specifier-seq.
	CVQualifier cv_qualifier = CVQualifier::None;

	// Constexpr/consteval/constinit specifiers (mutually exclusive)
	ConstexprSpecifier constexpr_spec = ConstexprSpecifier::None;

	// Inline specifier
	bool is_inline = false;

	// MSVC __declspec(selectany): emit as COMDAT SELECT_ANY so duplicates merge
	bool is_selectany = false;
	bool is_noreturn = false;

	// Linkage info (from __declspec or extern "C")
	Linkage linkage = Linkage::None;

	// Calling convention (from __cdecl, __stdcall, etc.)
	CallingConvention calling_convention = CallingConvention::Default;

	bool is_constexpr() const { return constexpr_spec == ConstexprSpecifier::Constexpr; }
	bool is_consteval() const { return constexpr_spec == ConstexprSpecifier::Consteval; }
	bool is_constinit() const { return constexpr_spec == ConstexprSpecifier::Constinit; }
};

// Context for parsing a function (where it lives)
struct FunctionParsingContext {
	FunctionKind kind = FunctionKind::Free;
	std::string_view parent_struct_name;		 // For members
	size_t parent_struct_type_index = 0;		 // Type index of parent struct
	StructDeclarationNode* parent_struct = nullptr;
	bool is_out_of_line = false;				 // A::f defined outside class
	std::vector<std::string_view> template_params;  // Enclosing template params
	AccessSpecifier access = AccessSpecifier::Public;
};

// Result of parsing function header (everything except the body)
struct ParsedFunctionHeader {
	TypeSpecifierNode* return_type = nullptr;
	Token name_token;
	ParsedParameterList params;
	MemberQualifiers member_quals;
	FunctionSpecifiers specifiers;
	StorageSpecifiers storage;
	TemplateParameterVector template_params;		  // If function template
	std::optional<ASTNode> requires_clause;		// C++20 requires
	std::optional<ASTNode> trailing_return_type;
};

// Result of signature validation (Phase 7)
enum class SignatureMismatch {
	None,						// Signatures match
	ParameterCount,				// Different number of parameters
	ParameterType,			   // Parameter types don't match
	ParameterCVQualifier,		  // Pointer/reference CV qualifiers don't match
	ParameterPointerLevel,	   // Pointer level CV qualifiers don't match
	ReturnType,				  // Return types don't match
	InternalError				  // Could not extract type information
};

struct SignatureValidationResult {
	SignatureMismatch mismatch = SignatureMismatch::None;
	size_t parameter_index = 0;	// Which parameter failed (1-based), if applicable
	std::string error_message;   // Detailed error message

	bool is_match() const { return mismatch == SignatureMismatch::None; }

	static SignatureValidationResult success() {
		return SignatureValidationResult{SignatureMismatch::None, 0, ""};
	}

	static SignatureValidationResult error(SignatureMismatch m, size_t param_idx = 0, std::string msg = "") {
		return SignatureValidationResult{m, param_idx, std::move(msg)};
	}
};

} // namespace FlashCpp
