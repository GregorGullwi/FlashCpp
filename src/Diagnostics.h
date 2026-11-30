#pragma once

#include <cstdint>
#include <deque>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "InlineVector.h"
#include "MigrationTelemetryConfig.h"
#include "SourceLocation.h"
#include "StringTable.h"
#include "StringBuilder.h"

// Structured diagnostic infrastructure (front-end rearchitecture, boundary 0).
//
// Ownership contract:
// - DiagnosticEngine instances accumulate Diagnostic records by value. Stored
//   records own message and argument text through stable engine-side storage,
//   notes (via pool indices), and a value-copy of the active
//   template-instantiation context captured at report time.
// - Text views and note-pool indices remain valid for the engine lifetime,
//   for engine-backed records. Record/note references follow vector invalidation
//   rules; indices of rolled-back records are invalid. Exception snapshots own
//   their independent text and note storage.
// - DiagnosticId values are stable forever and never derived from message
//   text. New IDs must take unused numbers inside their family block so a
//   later fixer registry keyed by DiagnosticId stays collision-free.
//
// Numeric ID block allocation:
//   0        reserved (None)
//   1001..1099  declarator and type-id syntax family
//   1051..1079  note-level IDs belonging to the declarator family
//   1101..1199  lexical numeric-literal family
//   1201..1299  constant-expression evaluation family
//   1301..1399  operator family
//   1401..1499  implicit enum conversion family
//   1501..1599  initialization family
//   1601..1699  semantic validity family
//   2000..2099  reserved for template instantiation family
//   3001..3099  implementation resource limits
//   3100+    unallocated

enum class DiagnosticSeverity : uint8_t {
	Note,
	Warning,
	Error,
	Fatal,
};

inline const char* diagnosticSeverityTag(DiagnosticSeverity severity) {
	switch (severity) {
	case DiagnosticSeverity::Note:
		return "note";
	case DiagnosticSeverity::Warning:
		return "warning";
	case DiagnosticSeverity::Fatal:
		return "fatal error";
	case DiagnosticSeverity::Error:
	default:
		return "error";
	}
}

enum class DiagnosticId : uint32_t {
	None = 0,
	ScratchAllocationLimit = 3001,
	AliasInstantiationDepthExceeded = 3002,

	// Declarator / type-id family (1001..1099).
	PointerToReferenceType = 1001,
	MultipleAsmSuffixesOnDeclarator = 1002,
	ExpectedCloseBracketAfterArraySize = 1003,
	DecltypeAutoCvQualifier = 1004,
	DecltypeAutoPointerOrReference = 1005,
	DecltypeAutoStructuredBinding = 1006,
	ParameterPackDataMember = 1007,
	InlineNamespaceNestedPrefix = 1008,
	InlineNamespaceReopenAsInline = 1009,
	StructuredBindingStorageClass = 1010,
	DesignatedInitializerAfterPositional = 1011,
	DesignatedInitializerOutOfOrder = 1012,
	AutoReturnTypeMismatch = 1013,
	AutoTypeDeductionFailure = 1014,
	MalformedFriendClassDeclaration = 1015,
	FriendClassNotDeclared = 1016,
	DefaultedFunctionNotSpecialMember = 1017,
	DeletedDefinitionNotFirstDeclaration = 1018,
	MissingDefaultArgumentForTrailingParameter = 1019,
	UnsupportedStaticMemberType = 1020,
	NoexceptSpecifierNotConstant = 1021,
	OutOfLineDefinitionMismatch = 1022,
	OutOfLineDefinitionMalformedTarget = 1023,
	OutOfLineDefinitionUnknownClass = 1024,
	OutOfLineDefinitionNotAClass = 1025,
	OutOfLineDefinitionNotAFunction = 1026,
	OutOfLineDefinitionAlreadyDefined = 1027,
	StaticMemberInitializerMalformed = 1028,
	ExpectedFunctionBodyOrSemicolon = 1029,
	ExpectedCloseParenAfterStaticMemberInitializer = 1030,
	OutOfLineMemberNotAttached = 1031,
	InvalidArrayBoundForMember = 1032,
	ArrayBoundForMemberMustBePositive = 1033,
	ExplicitSpecifierNotConstant = 1034,
	FunctionTypeDeclarator = 1035,
	InvalidBitfieldDeclaredType = 1036,
	BitfieldWidthExceedsType = 1037,
	NamedZeroWidthBitfield = 1038,
	OmittedArrayBoundNotOutermost = 1039,

	// Notes attached to declarator-family diagnostics (1051..1079).
	NoteToMatchOpeningBracket = 1051,

	// Lexical numeric-literal family (1101..1199).
	HexFloatRequiresBinaryExponent = 1101,
	InvalidIntegerLiteralSuffix = 1102,
	PreprocessingRejectedInput = 1103,

	// Constant-expression evaluation family (1201..1299).
	ConstantExpressionDivisionByZero = 1201,
	ConstantExpressionModuloByZero = 1202,
	ConstantExpressionShiftCountTooLarge = 1203,
	ConstantExpressionShiftOperationInvalid = 1204,
	ConstantExpressionSignedIntegerOverflow = 1205,
	ConstantExpressionIndeterminateValueRead = 1206,
	ConstantExpressionPointerCreationOutsideObject = 1207,
	ConstantExpressionOutOfBoundsAccess = 1208,
	ConstantExpressionPointerSubtractionDifferentObjects = 1209,
	ConstantExpressionRelationalComparisonDifferentObjects = 1210,
	ConstantExpressionUseAfterFree = 1211,
	ConstantExpressionArrayIndexOutOfBounds = 1212,
	ConstantExpressionNullPointerDereference = 1213,
	ConstantExpressionPointerPlusPointer = 1214,
	ConstantExpressionConstCastTypeChange = 1215,
	ConstantExpressionNarrowingConversion = 1217,
	ConstantExpressionNonConstexprCall = 1218,
	ConstantExpressionThrow = 1219,
	ConstantExpressionHeapAllocationLeak = 1220,
	ConstantExpressionNonAggregateInitialization = 1221,
	ConstantExpressionNoMatchingConstructor = 1222,
	ConstantExpressionEvaluationLimit = 1223,
	ConstantExpressionMemberNotFound = 1224,
	ConstantExpressionSubscriptRequiresArray = 1225,

	// Operator family (1301..1399).
	FloatingPointModuloOperator = 1301,
	FloatingPointBitwiseCompoundAssignment = 1302,
	FloatingPointShiftOperator = 1303,
	FloatingPointBitwiseOperator = 1304,
	AmbiguousOperatorOverload = 1305,
	StaticOperatorMustBeNonStaticMember = 1306,
	OperatorDefaultArgumentsForbidden = 1307,
	AssignmentOperatorArity = 1308,
	SubscriptOperatorArity = 1309,
	ArrowOperatorArity = 1310,
	IncrementDecrementOperatorForm = 1311,
	OrdinaryOperatorArity = 1312,
	DeletedCopyAssignment = 1313,
	DeletedMoveAssignment = 1314,
	ImmediateInvocationNotConstant = 1315,
	DeletedCopyConstructor = 1316,
	DeletedMoveConstructor = 1317,
	AssignmentToConstObject = 1318,
	OperatorOverloadNotFound = 1319,
	DeletedOperatorFunction = 1320,
	DeletedFunctionCall = 1321,
	DeletedDefaultConstructorCall = 1322,
	BitwiseNotRequiresIntegral = 1323,
	IncompatibleConditionalFunctionPointers = 1324,

	// Implicit enum conversion family (1401..1499).
	ScopedEnumImplicitConversion = 1401,
	ScopedEnumBinaryOperand = 1402,
	TypeTraitArgumentMustBeType = 1403,
	UnderlyingTypeRequiresEnum = 1404,

	// Initialization family (1501..1599).
	ConstinitInitializerNotConstant = 1501,
	ConstexprStaticMemberInitializerNotConstant = 1502,
	ExplicitConstructorCopyInitialization = 1503,
	AmbiguousConstructorCall = 1504,
	DllImportConstexprConflict = 1505,
	DllImportDataDefinition = 1506,
	NarrowingConversionInListInitialization = 1507,
	NoMatchingConstructor = 1508,
	ExplicitConversionFunctionCopyInitialization = 1509,
	TooManyInitializers = 1510,
	InitializerStringTooLongForArray = 1511,
	ArrayToNonPointerMemberInitializer = 1512,
	EmptyUnknownBoundArrayInitializer = 1513,
	AggregateInitializerForEmptyElementRequiresBraces = 1514,
	InvalidFunctionPointerNoexceptConversion = 1515,
	NoMatchingConversion = 1516,
	AmbiguousConversion = 1517,
	StaticReferenceInitializerRequiresConstantAddress = 1518,

	// Semantic validity family (1601..1699).
	RangeForBeginEndRequired = 1601,
	AmbiguousDerivedToBasePointerConversion = 1602,
	InaccessibleDerivedToBasePointerConversion = 1603,
	AmbiguousBuiltInSubscriptConversion = 1604,
	IncompleteSizeofOperand = 1605,
	DuplicateDeclaration = 1606,
	OverrideSpecifierNoBase = 1607,
	OverrideFinalFunction = 1608,
	DuplicateDirectBaseClass = 1609,
	AssignmentRequiresModifiableLvalue = 1610,
	AddressOfNonLvalue = 1611,
	InvalidArrayToScalarInitialization = 1612,
	StructuredBindingTupleLikeProtocolFailure = 1613,
	LambdaCaptureNotFound = 1614,
	UndeclaredQualifiedIdentifier = 1615,
	UndeclaredIdentifier = 1616,
	AccessControlViolation = 1617,
	AmbiguousQualifiedLookup = 1618,
	StaticAssertFailure = 1619,
	ControlReachesEndOfValueFunction = 1620,
	InvalidNoreturnAttribute = 1621,
	MemberFunctionPointerSignatureMismatch = 1622,
	NonStaticMemberUseInStaticFunction = 1623,
	AbstractClassInstantiation = 1624,
	StructuredBindingMemberCountMismatch = 1625,
	VirtualMemberFunctionAddressUnsupported = 1626,
	BitCastReferenceDestination = 1627,
	BitCastSizeMismatch = 1628,
	AmbiguousDerivedToBaseConversion = 1629,
	InaccessibleDerivedToBaseConversion = 1630,
	DerivedToBasePointerCastDepthUnsupported = 1631,
	MemberPointerOwnerNotClass = 1632,
	ReferenceMemberBindsTemporary = 1633,
	VirtualBaseMemberPointerAccessUnsupported = 1634,
	InvalidDataMemberPointerReceiver = 1635,
	InvalidStaticCastQualificationConversion = 1636,
	InvalidDataMemberPointerOperand = 1637,

	// Call-expression family (1701..1799).
	AmbiguousFunctionCall = 1701,
	AmbiguousCallOperator = 1702,
	AmbiguousMemberFunctionCall = 1703,
	NoViableFunctionCall = 1704,
	NoViableMemberFunctionCall = 1705,
	LambdaReturnTypeMismatch = 1706,
	NonStaticMemberFunctionCall = 1707,
	NoViableMemberFunctionTemplateCall = 1708,
	NoViableCallOperator = 1709,
	NonConstCallThroughConstReceiver = 1710,

	// Template and lookup family (1801..1899).
	NonDependentNameNotDeclaredBeforeTemplateDefinition = 1801,
	PartialSpecializationParameterListInvalid = 1802,
	HiddenFriendCallWithoutAssociatedArgument = 1803,
	MissingTemplateKeyword = 1804,
	ReferenceNonTypeTemplateParameterUnsupported = 1805,
	InvalidSizeofPackOperand = 1806,
	ExplicitInstantiationUnresolvedType = 1807,
	ExplicitInstantiationMissingPrimaryTemplate = 1808,
	ExplicitInstantiationNonClassTemplate = 1809,
	TemplateStaticAssertFailure = 1810,
	NonTypeTemplateDefaultEvaluationFailure = 1811,
	NonTypeAliasTargetUnsupported = 1812,
	AliasTemplateSpecializationForbidden = 1813,
	RecursiveAliasTemplateInstantiation = 1814,
	AliasTemplateArityMismatch = 1815,
	UnsupportedAliasTemplateTargetDeclarator = 1816,
	AliasTemplateArrayBoundUnresolved = 1817,
	FunctionTemplateArrayBoundUnresolved = 1818,
	ReferenceNonTypeTemplateArgumentTypeMismatch = 1819,
	TemplatePackLengthMismatch = 1820,
	AmbiguousClassTemplatePartialSpecialization = 1821,

	// Parser syntax family (1901..1999).
	UnexpectedToken = 1901,
	MissingSemicolon = 1902,
	UnexpectedEndOfFile = 1903,
	MalformedRequiresClause = 1904,
};

inline std::string_view diagnosticIdName(DiagnosticId id) {
	switch (id) {
	case DiagnosticId::ScratchAllocationLimit:
		return "ScratchAllocationLimit";
	case DiagnosticId::AliasInstantiationDepthExceeded:
		return "AliasInstantiationDepthExceeded";
	case DiagnosticId::PointerToReferenceType:
		return "PointerToReferenceType";
	case DiagnosticId::MultipleAsmSuffixesOnDeclarator:
		return "MultipleAsmSuffixesOnDeclarator";
	case DiagnosticId::ExpectedCloseBracketAfterArraySize:
		return "ExpectedCloseBracketAfterArraySize";
	case DiagnosticId::DecltypeAutoCvQualifier:
		return "DecltypeAutoCvQualifier";
	case DiagnosticId::DecltypeAutoPointerOrReference:
		return "DecltypeAutoPointerOrReference";
	case DiagnosticId::DecltypeAutoStructuredBinding:
		return "DecltypeAutoStructuredBinding";
	case DiagnosticId::ParameterPackDataMember:
		return "ParameterPackDataMember";
	case DiagnosticId::InlineNamespaceNestedPrefix:
		return "InlineNamespaceNestedPrefix";
	case DiagnosticId::InlineNamespaceReopenAsInline:
		return "InlineNamespaceReopenAsInline";
	case DiagnosticId::StructuredBindingStorageClass:
		return "StructuredBindingStorageClass";
	case DiagnosticId::DesignatedInitializerAfterPositional:
		return "DesignatedInitializerAfterPositional";
	case DiagnosticId::DesignatedInitializerOutOfOrder:
		return "DesignatedInitializerOutOfOrder";
	case DiagnosticId::AutoReturnTypeMismatch:
		return "AutoReturnTypeMismatch";
	case DiagnosticId::AutoTypeDeductionFailure:
		return "AutoTypeDeductionFailure";
	case DiagnosticId::MalformedFriendClassDeclaration:
		return "MalformedFriendClassDeclaration";
	case DiagnosticId::FriendClassNotDeclared:
		return "FriendClassNotDeclared";
	case DiagnosticId::DefaultedFunctionNotSpecialMember:
		return "DefaultedFunctionNotSpecialMember";
	case DiagnosticId::DeletedDefinitionNotFirstDeclaration:
		return "DeletedDefinitionNotFirstDeclaration";
	case DiagnosticId::MissingDefaultArgumentForTrailingParameter:
		return "MissingDefaultArgumentForTrailingParameter";
	case DiagnosticId::UnsupportedStaticMemberType:
		return "UnsupportedStaticMemberType";
	case DiagnosticId::NoexceptSpecifierNotConstant:
		return "NoexceptSpecifierNotConstant";
	case DiagnosticId::ExplicitSpecifierNotConstant:
		return "ExplicitSpecifierNotConstant";
	case DiagnosticId::FunctionTypeDeclarator:
		return "FunctionTypeDeclarator";
	case DiagnosticId::InvalidBitfieldDeclaredType:
		return "InvalidBitfieldDeclaredType";
	case DiagnosticId::BitfieldWidthExceedsType:
		return "BitfieldWidthExceedsType";
	case DiagnosticId::NamedZeroWidthBitfield:
		return "NamedZeroWidthBitfield";
	case DiagnosticId::OmittedArrayBoundNotOutermost:
		return "OmittedArrayBoundNotOutermost";
	case DiagnosticId::OutOfLineDefinitionMismatch:
		return "OutOfLineDefinitionMismatch";
	case DiagnosticId::OutOfLineDefinitionMalformedTarget:
		return "OutOfLineDefinitionMalformedTarget";
	case DiagnosticId::OutOfLineDefinitionUnknownClass:
		return "OutOfLineDefinitionUnknownClass";
	case DiagnosticId::OutOfLineDefinitionNotAClass:
		return "OutOfLineDefinitionNotAClass";
	case DiagnosticId::OutOfLineDefinitionNotAFunction:
		return "OutOfLineDefinitionNotAFunction";
	case DiagnosticId::OutOfLineDefinitionAlreadyDefined:
		return "OutOfLineDefinitionAlreadyDefined";
	case DiagnosticId::StaticMemberInitializerMalformed:
		return "StaticMemberInitializerMalformed";
	case DiagnosticId::ExpectedFunctionBodyOrSemicolon:
		return "ExpectedFunctionBodyOrSemicolon";
	case DiagnosticId::ExpectedCloseParenAfterStaticMemberInitializer:
		return "ExpectedCloseParenAfterStaticMemberInitializer";
	case DiagnosticId::OutOfLineMemberNotAttached:
		return "OutOfLineMemberNotAttached";
	case DiagnosticId::InvalidArrayBoundForMember:
		return "InvalidArrayBoundForMember";
	case DiagnosticId::ArrayBoundForMemberMustBePositive:
		return "ArrayBoundForMemberMustBePositive";
	case DiagnosticId::NoteToMatchOpeningBracket:
		return "NoteToMatchOpeningBracket";
	case DiagnosticId::HexFloatRequiresBinaryExponent:
		return "HexFloatRequiresBinaryExponent";
	case DiagnosticId::InvalidIntegerLiteralSuffix:
		return "InvalidIntegerLiteralSuffix";
	case DiagnosticId::PreprocessingRejectedInput:
		return "PreprocessingRejectedInput";
	case DiagnosticId::ConstantExpressionDivisionByZero:
		return "ConstantExpressionDivisionByZero";
	case DiagnosticId::ConstantExpressionModuloByZero:
		return "ConstantExpressionModuloByZero";
	case DiagnosticId::ConstantExpressionShiftCountTooLarge:
		return "ConstantExpressionShiftCountTooLarge";
	case DiagnosticId::ConstantExpressionShiftOperationInvalid:
		return "ConstantExpressionShiftOperationInvalid";
	case DiagnosticId::ConstantExpressionSignedIntegerOverflow:
		return "ConstantExpressionSignedIntegerOverflow";
	case DiagnosticId::ConstantExpressionIndeterminateValueRead:
		return "ConstantExpressionIndeterminateValueRead";
	case DiagnosticId::ConstantExpressionPointerCreationOutsideObject:
		return "ConstantExpressionPointerCreationOutsideObject";
	case DiagnosticId::ConstantExpressionOutOfBoundsAccess:
		return "ConstantExpressionOutOfBoundsAccess";
	case DiagnosticId::ConstantExpressionPointerSubtractionDifferentObjects:
		return "ConstantExpressionPointerSubtractionDifferentObjects";
	case DiagnosticId::ConstantExpressionRelationalComparisonDifferentObjects:
		return "ConstantExpressionRelationalComparisonDifferentObjects";
	case DiagnosticId::ConstantExpressionUseAfterFree:
		return "ConstantExpressionUseAfterFree";
	case DiagnosticId::ConstantExpressionArrayIndexOutOfBounds:
		return "ConstantExpressionArrayIndexOutOfBounds";
	case DiagnosticId::ConstantExpressionNullPointerDereference:
		return "ConstantExpressionNullPointerDereference";
	case DiagnosticId::ConstantExpressionPointerPlusPointer:
		return "ConstantExpressionPointerPlusPointer";
	case DiagnosticId::ConstantExpressionConstCastTypeChange:
		return "ConstantExpressionConstCastTypeChange";
	case DiagnosticId::ConstantExpressionNarrowingConversion:
		return "ConstantExpressionNarrowingConversion";
	case DiagnosticId::ConstantExpressionNonConstexprCall:
		return "ConstantExpressionNonConstexprCall";
	case DiagnosticId::ConstantExpressionThrow:
		return "ConstantExpressionThrow";
	case DiagnosticId::ConstantExpressionHeapAllocationLeak:
		return "ConstantExpressionHeapAllocationLeak";
	case DiagnosticId::ConstantExpressionNonAggregateInitialization:
		return "ConstantExpressionNonAggregateInitialization";
	case DiagnosticId::ConstantExpressionNoMatchingConstructor:
		return "ConstantExpressionNoMatchingConstructor";
	case DiagnosticId::ConstantExpressionEvaluationLimit:
		return "ConstantExpressionEvaluationLimit";
	case DiagnosticId::ConstantExpressionMemberNotFound:
		return "ConstantExpressionMemberNotFound";
	case DiagnosticId::ConstantExpressionSubscriptRequiresArray:
		return "ConstantExpressionSubscriptRequiresArray";
	case DiagnosticId::FloatingPointModuloOperator:
		return "FloatingPointModuloOperator";
	case DiagnosticId::FloatingPointBitwiseCompoundAssignment:
		return "FloatingPointBitwiseCompoundAssignment";
	case DiagnosticId::FloatingPointShiftOperator:
		return "FloatingPointShiftOperator";
	case DiagnosticId::FloatingPointBitwiseOperator:
		return "FloatingPointBitwiseOperator";
	case DiagnosticId::AmbiguousOperatorOverload:
		return "AmbiguousOperatorOverload";
	case DiagnosticId::StaticOperatorMustBeNonStaticMember:
		return "StaticOperatorMustBeNonStaticMember";
	case DiagnosticId::OperatorDefaultArgumentsForbidden:
		return "OperatorDefaultArgumentsForbidden";
	case DiagnosticId::AssignmentOperatorArity:
		return "AssignmentOperatorArity";
	case DiagnosticId::SubscriptOperatorArity:
		return "SubscriptOperatorArity";
	case DiagnosticId::ArrowOperatorArity:
		return "ArrowOperatorArity";
	case DiagnosticId::IncrementDecrementOperatorForm:
		return "IncrementDecrementOperatorForm";
	case DiagnosticId::OrdinaryOperatorArity:
		return "OrdinaryOperatorArity";
	case DiagnosticId::DeletedCopyAssignment:
		return "DeletedCopyAssignment";
	case DiagnosticId::DeletedMoveAssignment:
		return "DeletedMoveAssignment";
	case DiagnosticId::ImmediateInvocationNotConstant:
		return "ImmediateInvocationNotConstant";
	case DiagnosticId::DeletedCopyConstructor:
		return "DeletedCopyConstructor";
	case DiagnosticId::DeletedMoveConstructor:
		return "DeletedMoveConstructor";
	case DiagnosticId::AssignmentToConstObject:
		return "AssignmentToConstObject";
	case DiagnosticId::OperatorOverloadNotFound:
		return "OperatorOverloadNotFound";
	case DiagnosticId::DeletedOperatorFunction:
		return "DeletedOperatorFunction";
	case DiagnosticId::DeletedFunctionCall:
		return "DeletedFunctionCall";
	case DiagnosticId::DeletedDefaultConstructorCall:
		return "DeletedDefaultConstructorCall";
	case DiagnosticId::BitwiseNotRequiresIntegral:
		return "BitwiseNotRequiresIntegral";
	case DiagnosticId::IncompatibleConditionalFunctionPointers:
		return "IncompatibleConditionalFunctionPointers";
	case DiagnosticId::ScopedEnumImplicitConversion:
		return "ScopedEnumImplicitConversion";
	case DiagnosticId::ScopedEnumBinaryOperand:
		return "ScopedEnumBinaryOperand";
	case DiagnosticId::TypeTraitArgumentMustBeType:
		return "TypeTraitArgumentMustBeType";
	case DiagnosticId::UnderlyingTypeRequiresEnum:
		return "UnderlyingTypeRequiresEnum";
	case DiagnosticId::ConstinitInitializerNotConstant:
		return "ConstinitInitializerNotConstant";
	case DiagnosticId::ConstexprStaticMemberInitializerNotConstant:
		return "ConstexprStaticMemberInitializerNotConstant";
	case DiagnosticId::ExplicitConstructorCopyInitialization:
		return "ExplicitConstructorCopyInitialization";
	case DiagnosticId::ExplicitConversionFunctionCopyInitialization:
		return "ExplicitConversionFunctionCopyInitialization";
	case DiagnosticId::TooManyInitializers:
		return "TooManyInitializers";
	case DiagnosticId::InitializerStringTooLongForArray:
		return "InitializerStringTooLongForArray";
	case DiagnosticId::ArrayToNonPointerMemberInitializer:
		return "ArrayToNonPointerMemberInitializer";
	case DiagnosticId::EmptyUnknownBoundArrayInitializer:
		return "EmptyUnknownBoundArrayInitializer";
	case DiagnosticId::AggregateInitializerForEmptyElementRequiresBraces:
		return "AggregateInitializerForEmptyElementRequiresBraces";
	case DiagnosticId::InvalidFunctionPointerNoexceptConversion:
		return "InvalidFunctionPointerNoexceptConversion";
	case DiagnosticId::NoMatchingConversion:
		return "NoMatchingConversion";
	case DiagnosticId::AmbiguousConversion:
		return "AmbiguousConversion";
	case DiagnosticId::StaticReferenceInitializerRequiresConstantAddress:
		return "StaticReferenceInitializerRequiresConstantAddress";
	case DiagnosticId::AmbiguousConstructorCall:
		return "AmbiguousConstructorCall";
	case DiagnosticId::DllImportConstexprConflict:
		return "DllImportConstexprConflict";
	case DiagnosticId::DllImportDataDefinition:
		return "DllImportDataDefinition";
	case DiagnosticId::NarrowingConversionInListInitialization:
		return "NarrowingConversionInListInitialization";
	case DiagnosticId::NoMatchingConstructor:
		return "NoMatchingConstructor";
	case DiagnosticId::RangeForBeginEndRequired:
		return "RangeForBeginEndRequired";
	case DiagnosticId::AmbiguousDerivedToBasePointerConversion:
		return "AmbiguousDerivedToBasePointerConversion";
	case DiagnosticId::InaccessibleDerivedToBasePointerConversion:
		return "InaccessibleDerivedToBasePointerConversion";
	case DiagnosticId::AmbiguousBuiltInSubscriptConversion:
		return "AmbiguousBuiltInSubscriptConversion";
	case DiagnosticId::IncompleteSizeofOperand:
		return "IncompleteSizeofOperand";
	case DiagnosticId::DuplicateDeclaration:
		return "DuplicateDeclaration";
	case DiagnosticId::OverrideSpecifierNoBase:
		return "OverrideSpecifierNoBase";
	case DiagnosticId::OverrideFinalFunction:
		return "OverrideFinalFunction";
	case DiagnosticId::DuplicateDirectBaseClass:
		return "DuplicateDirectBaseClass";
	case DiagnosticId::AssignmentRequiresModifiableLvalue:
		return "AssignmentRequiresModifiableLvalue";
	case DiagnosticId::AddressOfNonLvalue:
		return "AddressOfNonLvalue";
	case DiagnosticId::InvalidArrayToScalarInitialization:
		return "InvalidArrayToScalarInitialization";
	case DiagnosticId::StructuredBindingTupleLikeProtocolFailure:
		return "StructuredBindingTupleLikeProtocolFailure";
	case DiagnosticId::LambdaCaptureNotFound:
		return "LambdaCaptureNotFound";
	case DiagnosticId::UndeclaredQualifiedIdentifier:
		return "UndeclaredQualifiedIdentifier";
	case DiagnosticId::UndeclaredIdentifier:
		return "UndeclaredIdentifier";
	case DiagnosticId::AccessControlViolation:
		return "AccessControlViolation";
	case DiagnosticId::AmbiguousQualifiedLookup:
		return "AmbiguousQualifiedLookup";
	case DiagnosticId::StaticAssertFailure:
		return "StaticAssertFailure";
	case DiagnosticId::ControlReachesEndOfValueFunction:
		return "ControlReachesEndOfValueFunction";
	case DiagnosticId::InvalidNoreturnAttribute:
		return "InvalidNoreturnAttribute";
	case DiagnosticId::MemberFunctionPointerSignatureMismatch:
		return "MemberFunctionPointerSignatureMismatch";
	case DiagnosticId::NonStaticMemberUseInStaticFunction:
		return "NonStaticMemberUseInStaticFunction";
	case DiagnosticId::AbstractClassInstantiation:
		return "AbstractClassInstantiation";
	case DiagnosticId::StructuredBindingMemberCountMismatch:
		return "StructuredBindingMemberCountMismatch";
	case DiagnosticId::VirtualMemberFunctionAddressUnsupported:
		return "VirtualMemberFunctionAddressUnsupported";
	case DiagnosticId::BitCastReferenceDestination:
		return "BitCastReferenceDestination";
	case DiagnosticId::BitCastSizeMismatch:
		return "BitCastSizeMismatch";
	case DiagnosticId::AmbiguousDerivedToBaseConversion:
		return "AmbiguousDerivedToBaseConversion";
	case DiagnosticId::InaccessibleDerivedToBaseConversion:
		return "InaccessibleDerivedToBaseConversion";
	case DiagnosticId::DerivedToBasePointerCastDepthUnsupported:
		return "DerivedToBasePointerCastDepthUnsupported";
	case DiagnosticId::MemberPointerOwnerNotClass:
		return "MemberPointerOwnerNotClass";
	case DiagnosticId::ReferenceMemberBindsTemporary:
		return "ReferenceMemberBindsTemporary";
	case DiagnosticId::VirtualBaseMemberPointerAccessUnsupported:
		return "VirtualBaseMemberPointerAccessUnsupported";
	case DiagnosticId::InvalidDataMemberPointerReceiver:
		return "InvalidDataMemberPointerReceiver";
	case DiagnosticId::InvalidStaticCastQualificationConversion:
		return "InvalidStaticCastQualificationConversion";
	case DiagnosticId::InvalidDataMemberPointerOperand:
		return "InvalidDataMemberPointerOperand";
	case DiagnosticId::AmbiguousFunctionCall:
		return "AmbiguousFunctionCall";
	case DiagnosticId::AmbiguousCallOperator:
		return "AmbiguousCallOperator";
	case DiagnosticId::AmbiguousMemberFunctionCall:
		return "AmbiguousMemberFunctionCall";
	case DiagnosticId::NoViableFunctionCall:
		return "NoViableFunctionCall";
	case DiagnosticId::NoViableMemberFunctionCall:
		return "NoViableMemberFunctionCall";
	case DiagnosticId::LambdaReturnTypeMismatch:
		return "LambdaReturnTypeMismatch";
	case DiagnosticId::NonStaticMemberFunctionCall:
		return "NonStaticMemberFunctionCall";
	case DiagnosticId::NoViableMemberFunctionTemplateCall:
		return "NoViableMemberFunctionTemplateCall";
	case DiagnosticId::NoViableCallOperator:
		return "NoViableCallOperator";
	case DiagnosticId::NonConstCallThroughConstReceiver:
		return "NonConstCallThroughConstReceiver";
	case DiagnosticId::NonDependentNameNotDeclaredBeforeTemplateDefinition:
		return "NonDependentNameNotDeclaredBeforeTemplateDefinition";
	case DiagnosticId::PartialSpecializationParameterListInvalid:
		return "PartialSpecializationParameterListInvalid";
	case DiagnosticId::HiddenFriendCallWithoutAssociatedArgument:
		return "HiddenFriendCallWithoutAssociatedArgument";
	case DiagnosticId::MissingTemplateKeyword:
		return "MissingTemplateKeyword";
	case DiagnosticId::ReferenceNonTypeTemplateParameterUnsupported:
		return "ReferenceNonTypeTemplateParameterUnsupported";
	case DiagnosticId::InvalidSizeofPackOperand:
		return "InvalidSizeofPackOperand";
	case DiagnosticId::ExplicitInstantiationUnresolvedType:
		return "ExplicitInstantiationUnresolvedType";
	case DiagnosticId::ExplicitInstantiationMissingPrimaryTemplate:
		return "ExplicitInstantiationMissingPrimaryTemplate";
	case DiagnosticId::ExplicitInstantiationNonClassTemplate:
		return "ExplicitInstantiationNonClassTemplate";
	case DiagnosticId::TemplateStaticAssertFailure:
		return "TemplateStaticAssertFailure";
	case DiagnosticId::NonTypeTemplateDefaultEvaluationFailure:
		return "NonTypeTemplateDefaultEvaluationFailure";
	case DiagnosticId::NonTypeAliasTargetUnsupported:
		return "NonTypeAliasTargetUnsupported";
	case DiagnosticId::AliasTemplateSpecializationForbidden:
		return "AliasTemplateSpecializationForbidden";
	case DiagnosticId::RecursiveAliasTemplateInstantiation:
		return "RecursiveAliasTemplateInstantiation";
	case DiagnosticId::AliasTemplateArityMismatch:
		return "AliasTemplateArityMismatch";
	case DiagnosticId::UnsupportedAliasTemplateTargetDeclarator:
		return "UnsupportedAliasTemplateTargetDeclarator";
	case DiagnosticId::AliasTemplateArrayBoundUnresolved:
		return "AliasTemplateArrayBoundUnresolved";
	case DiagnosticId::FunctionTemplateArrayBoundUnresolved:
		return "FunctionTemplateArrayBoundUnresolved";
	case DiagnosticId::ReferenceNonTypeTemplateArgumentTypeMismatch:
		return "ReferenceNonTypeTemplateArgumentTypeMismatch";
	case DiagnosticId::TemplatePackLengthMismatch:
		return "TemplatePackLengthMismatch";
	case DiagnosticId::AmbiguousClassTemplatePartialSpecialization:
		return "AmbiguousClassTemplatePartialSpecialization";
	case DiagnosticId::UnexpectedToken:
		return "UnexpectedToken";
	case DiagnosticId::MissingSemicolon:
		return "MissingSemicolon";
	case DiagnosticId::UnexpectedEndOfFile:
		return "UnexpectedEndOfFile";
	case DiagnosticId::MalformedRequiresClause:
		return "MalformedRequiresClause";
	case DiagnosticId::None:
	default:
		return "None";
	}
}

inline uint32_t diagnosticIdNumber(DiagnosticId id) {
	return static_cast<uint32_t>(id);
}

// Machine-consumable identity tag appended to every rendered primary and note
// line: "[<Name>#<number>]". The trailing bracket token is the stable
// assertion anchor for tooling and future runner diagnostic assertions; the
// leading "path:line:col:" prefix carries the deterministic location. Neither
// requires parsing message prose.
inline void appendDiagnosticIdTag(StringBuilder& builder, DiagnosticId id) {
	builder.append(" [");
	builder.append(diagnosticIdName(id));
	builder.append('#');
	builder.append(static_cast<int64_t>(diagnosticIdNumber(id)));
	builder.append(']');
}

// One structured substitution slot for a message template. Templates use "{}"
// placeholders consumed left to right. Text arguments passed to report() are
// copied into stable DiagnosticEngine storage before the record is retained.
struct DiagnosticArgument {
	enum class Kind : uint8_t {
		SignedInteger,
		UnsignedInteger,
		Text,
		InternedText,
	};

	Kind kind = Kind::SignedInteger;

	union Value {
		int64_t signed_value;
		uint64_t unsigned_value;
		StringHandle interned_text;

		Value() noexcept : signed_value(0) {}
	} value{};

	std::string_view text_value{};

	static DiagnosticArgument signedInteger(int64_t argument_value) {
		DiagnosticArgument argument;
		argument.kind = Kind::SignedInteger;
		argument.value.signed_value = argument_value;
		return argument;
	}

	static DiagnosticArgument unsignedInteger(uint64_t argument_value) {
		DiagnosticArgument argument;
		argument.kind = Kind::UnsignedInteger;
		argument.value.unsigned_value = argument_value;
		return argument;
	}

	static DiagnosticArgument text(std::string_view argument_text) {
		DiagnosticArgument argument;
		argument.kind = Kind::Text;
		argument.text_value = argument_text;
		return argument;
	}

	static DiagnosticArgument internedText(StringHandle argument_handle) {
		DiagnosticArgument argument;
		argument.kind = Kind::InternedText;
		argument.value.interned_text = argument_handle;
		return argument;
	}
};

// Secondary explanation anchored to its own source position. Stored in the
// engine-owned note pool; diagnostics reference notes by pool index.
struct DiagnosticNote {
	DiagnosticId id = DiagnosticId::None;
	SourceLocation location{};
	std::string_view message_template{};
	TemplateVector<DiagnosticArgument, 2> arguments;
};

// One level of active template-instantiation nesting captured with each
// diagnostic. Depth is implied by frame order (outermost first); namespaces
// are lexical-scope context and intentionally not part of this record.
struct TemplateInstantiationFrame {
	StringHandle template_name{};
	SourceLocation point_of_instantiation{};
};

struct Diagnostic {
	DiagnosticId id = DiagnosticId::None;
	DiagnosticSeverity severity = DiagnosticSeverity::Error;
	SourceLocation location{};
	SourceRange range{};
	std::string_view message_template{};
	TemplateVector<DiagnosticArgument, 3> arguments;
	TemplateVector<uint32_t, 2> note_indices;
	TemplateVector<TemplateInstantiationFrame, 4> instantiation_context;

	bool has_range() const {
		return range.is_valid();
	}
};

// Inventory of diagnostics still emitted outside this engine (legacy CompileError
// strings and ParseResult errors). Disabled when
// FLASHCPP_TRACK_OUTSIDE_ENGINE_DIAGNOSTICS=0.
inline uint64_t gDiagnosticsEmittedOutsideEngine = 0;

inline void recordDiagnosticEmittedOutsideEngine() {
	FLASHCPP_OUTSIDE_ENGINE_DIAGNOSTIC_BODY(++gDiagnosticsEmittedOutsideEngine);
}

inline uint64_t diagnosticsEmittedOutsideEngineCount() {
	return gDiagnosticsEmittedOutsideEngine;
}

// Append the message template with sequential "{}" placeholder substitution.
// Contract: templates carry exactly one placeholder per argument. A missing
// argument renders nothing for its placeholder rather than guessing content.
inline void appendFormattedDiagnosticMessage(
	StringBuilder& builder,
	std::string_view message_template,
	std::span<const DiagnosticArgument> arguments) {
	size_t next_argument = 0;
	size_t cursor = 0;
	while (cursor < message_template.size()) {
		size_t placeholder = message_template.find("{}", cursor);
		if (placeholder == std::string_view::npos) {
			builder.append(message_template.substr(cursor));
			return;
		}
		builder.append(message_template.substr(cursor, placeholder - cursor));
		if (next_argument < arguments.size()) {
			const DiagnosticArgument& argument = arguments[next_argument];
			switch (argument.kind) {
			case DiagnosticArgument::Kind::SignedInteger:
				builder.append(argument.value.signed_value);
				break;
			case DiagnosticArgument::Kind::UnsignedInteger:
				builder.append(argument.value.unsigned_value);
				break;
			case DiagnosticArgument::Kind::InternedText:
				builder.append(argument.value.interned_text);
				break;
			case DiagnosticArgument::Kind::Text:
				builder.append(argument.text_value);
				break;
			}
			++next_argument;
		}
		cursor = placeholder + 2;
	}
}

inline std::string renderDiagnosticMessage(
	std::string_view message_template,
	std::span<const DiagnosticArgument> arguments) {
	StringBuilder builder;
	appendFormattedDiagnosticMessage(builder, message_template, arguments);
	return std::string(builder.commit());
}

class DiagnosticTransaction;

class DiagnosticEngine {
	friend class DiagnosticTransaction;

public:
	// RAII frame for nested template-instantiation context. Frames snapshot
	// into reported diagnostics by value, so unwinding cannot corrupt them.
	class TemplateContextGuard {
	public:
		TemplateContextGuard(DiagnosticEngine& owner, StringHandle name, SourceLocation point_of_instantiation)
			: engine_(owner), active_(true) {
			engine_.pushTemplateContext(name, point_of_instantiation);
		}

		~TemplateContextGuard() {
			if (active_) {
				engine_.popTemplateContext();
			}
		}

		TemplateContextGuard(const TemplateContextGuard&) = delete;
		TemplateContextGuard& operator=(const TemplateContextGuard&) = delete;

	private:
		DiagnosticEngine& engine_;
		bool active_;
	};

	DiagnosticEngine() = default;
	DiagnosticEngine(const DiagnosticEngine&) = delete;
	DiagnosticEngine& operator=(const DiagnosticEngine&) = delete;

	uint32_t report(DiagnosticId id, DiagnosticSeverity severity, SourceLocation location,
					std::string_view message_template, std::span<const DiagnosticArgument> arguments) {
		Diagnostic diagnostic;
		diagnostic.id = id;
		diagnostic.severity = severity;
		diagnostic.location = location;
		diagnostic.message_template = storeText(message_template);
		copyArguments(diagnostic.arguments, arguments);
		snapshotInstantiationContext(diagnostic);
		return append(std::move(diagnostic));
	}

	uint32_t reportWithRange(DiagnosticId id, DiagnosticSeverity severity, SourceLocation location,
							 SourceRange range, std::string_view message_template,
							 std::span<const DiagnosticArgument> arguments) {
		uint32_t index = report(id, severity, location, message_template, arguments);
		diagnostics_[index].range = range;
		return index;
	}

	void attachNote(uint32_t diagnostic_index, DiagnosticId id, SourceLocation location, std::string_view message_template,
		std::span<const DiagnosticArgument> arguments) {
		if (active_transaction_ != nullptr) recordNoteAttachment(diagnostic_index);
		DiagnosticNote note;
		note.id = id;
		note.location = location;
		note.message_template = storeText(message_template);
		copyArguments(note.arguments, arguments);
		uint32_t note_index = static_cast<uint32_t>(note_pool_.size());
		note_pool_.push_back(std::move(note));
		diagnostics_[diagnostic_index].note_indices.push_back(note_index);
	}

	void pushTemplateContext(StringHandle name, SourceLocation point_of_instantiation) {
		template_context_.push_back(TemplateInstantiationFrame{name, point_of_instantiation});
	}

	void popTemplateContext() {
		template_context_.pop_back();
	}

	size_t templateContextDepth() const {
		return template_context_.size();
	}

	std::span<const Diagnostic> diagnostics() const {
		return diagnostics_;
	}

	const Diagnostic& diagnostic(uint32_t index) const {
		return diagnostics_[index];
	}

	const DiagnosticNote& note(uint32_t pool_index) const {
		return note_pool_[pool_index];
	}

	std::span<const DiagnosticNote> notes() const noexcept { return note_pool_; }

	size_t count(DiagnosticSeverity severity) const {
		return severity_counts_[static_cast<size_t>(severity)];
	}

	bool hasErrors() const {
		return count(DiagnosticSeverity::Error) > 0 || count(DiagnosticSeverity::Fatal) > 0;
	}

private:
	struct NoteAttachmentUndo {
		size_t note_count;
		uint32_t diagnostic_index;
	};

	void recordNoteAttachment(uint32_t diagnostic_index);

	uint32_t append(Diagnostic diagnostic) {
		const DiagnosticSeverity severity = diagnostic.severity;
		diagnostics_.push_back(std::move(diagnostic));
		++severity_counts_[static_cast<size_t>(severity)];
		return static_cast<uint32_t>(diagnostics_.size() - 1);
	}

	std::string_view storeText(std::string_view text) {
		text_storage_.emplace_back(text);
		return text_storage_.back();
	}

	template <size_t kInlineCapacity>
	void copyArguments(TemplateVector<DiagnosticArgument, kInlineCapacity>& target,
					   std::span<const DiagnosticArgument> source) {
		for (const DiagnosticArgument& argument : source) {
			DiagnosticArgument stored_argument = argument;
			if (stored_argument.kind == DiagnosticArgument::Kind::Text) {
				stored_argument.text_value = storeText(stored_argument.text_value);
			}
			target.push_back(stored_argument);
		}
	}

	void snapshotInstantiationContext(Diagnostic& diagnostic) const {
		for (const TemplateInstantiationFrame& frame : template_context_) {
			diagnostic.instantiation_context.push_back(frame);
		}
	}

	std::vector<Diagnostic> diagnostics_;
	std::vector<DiagnosticNote> note_pool_;
	std::vector<TemplateInstantiationFrame> template_context_;
	std::deque<std::string> text_storage_;
	size_t severity_counts_[4] = {0, 0, 0, 0};
	std::vector<NoteAttachmentUndo> note_attachment_undos_;
	DiagnosticTransaction* active_transaction_ = nullptr;
};

// Candidate-local record publication. Nested commits remain provisional;
// backing text and notes stay engine-owned for borrowed diagnostic views.
// Template-context guards own their independent stack. Required instantiation
// diagnostics must remain outside a candidate-local transaction.
class DiagnosticTransaction {
public:
	explicit DiagnosticTransaction(DiagnosticEngine& engine);
	~DiagnosticTransaction() noexcept;
	DiagnosticTransaction(const DiagnosticTransaction&) = delete;
	DiagnosticTransaction& operator=(const DiagnosticTransaction&) = delete;
	DiagnosticTransaction(DiagnosticTransaction&&) = delete;
	DiagnosticTransaction& operator=(DiagnosticTransaction&&) = delete;

	void validateCompletion() const;
	void commit();
	void rollback();

private:
	DiagnosticEngine* engine_;
	DiagnosticTransaction* parent_;
	size_t diagnostic_count_;
	size_t note_undo_count_;
};

// Resolve a location to "path:line:col: " using the translation-unit file
// table. Unknown file indices render as "<unknown>" like existing reporters.
inline void appendDiagnosticLocationPrefix(StringBuilder& builder,
										   SourceLocation location,
										   const std::deque<std::string>& file_paths) {
	if (location.file_index < file_paths.size()) {
		builder.append(file_paths[location.file_index]);
	} else {
		builder.append("<unknown>");
	}
	builder.append(':');
	builder.append(static_cast<int64_t>(location.line));
	builder.append(':');
	builder.append(static_cast<int64_t>(location.column));
	builder.append(": ");
}

inline void appendRenderedDiagnosticLines(StringBuilder& builder, const Diagnostic& diagnostic, std::span<const DiagnosticNote> notes,
	const std::deque<std::string>& file_paths) {
	appendDiagnosticLocationPrefix(builder, diagnostic.location, file_paths);
	builder.append(diagnosticSeverityTag(diagnostic.severity));
	builder.append(": ");
	appendFormattedDiagnosticMessage(builder, diagnostic.message_template, diagnostic.arguments);
	appendDiagnosticIdTag(builder, diagnostic.id);

	for (const TemplateInstantiationFrame& frame : diagnostic.instantiation_context) {
		if (!frame.template_name.isValid()) {
			continue;
		}
		builder.append('\n');
		builder.append("  in instantiation of '");
		builder.append(frame.template_name);
		builder.append("' requested here");
	}

	for (uint32_t note_index : diagnostic.note_indices) {
		const DiagnosticNote& note = notes[note_index];
		builder.append('\n');
		if (note.location.is_valid()) {
			appendDiagnosticLocationPrefix(builder, note.location, file_paths);
		} else {
			builder.append("  ");
		}
		builder.append("note: ");
		appendFormattedDiagnosticMessage(builder, note.message_template, note.arguments);
		appendDiagnosticIdTag(builder, note.id);
	}
}

inline void appendRenderedDiagnosticLines(StringBuilder& builder, const Diagnostic& diagnostic, const DiagnosticEngine& engine,
	const std::deque<std::string>& file_paths) {
	appendRenderedDiagnosticLines(builder, diagnostic, engine.notes(), file_paths);
}

inline std::string renderDiagnostic(const Diagnostic& diagnostic, std::span<const DiagnosticNote> notes,
	const std::deque<std::string>& file_paths) {
	StringBuilder builder;
	appendRenderedDiagnosticLines(builder, diagnostic, notes, file_paths);
	return std::string(builder.commit());
}

inline std::string renderDiagnostic(const Diagnostic& diagnostic, const DiagnosticEngine& engine, const std::deque<std::string>& file_paths) {
	return renderDiagnostic(diagnostic, engine.notes(), file_paths);
}
