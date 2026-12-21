#pragma once
#include "IRTypes_Registers.h"
#include "InlineVector.h"
#include "TypeQualifiers.h"

class ConstructorDeclarationNode;

#define USE_GLOBAL_OPERAND_STORAGE

#ifndef USE_GLOBAL_OPERAND_STORAGE

// Vector-based storage (current implementation)
class OperandStorage {
public:
	OperandStorage() = default;

	// Constructor from vector (move semantics) - for backward compatibility
	explicit OperandStorage(std::vector<IrOperand>&& operands)
		: operands_(std::move(operands)) {}

	// Add operand directly (for builder pattern)
	void addOperand(IrOperand&& operand) {
		operands_.push_back(std::move(operand));
	}

	// Reserve space for operands (optimization)
	void reserve(size_t capacity) {
		operands_.reserve(capacity);
	}

	// Get operand count
	size_t size() const {
		return operands_.size();
	}

	// Access operand by index
	const IrOperand& operator[](size_t index) const {
		return operands_[index];
	}

	// Safe access with optional
	std::optional<IrOperand> getSafe(size_t index) const {
		return index < operands_.size()
				   ? std::optional<IrOperand>{operands_[index]}
				   : std::optional<IrOperand>{};
	}

private:
	std::vector<IrOperand> operands_;
};

#else // USE_GLOBAL_OPERAND_STORAGE

// Chunked storage (optimized implementation)
#include <vector>

// Global operand storage - all operands from all instructions stored here
class GlobalOperandStorage {
public:
	static GlobalOperandStorage& instance() {
		static GlobalOperandStorage storage;
		return storage;
	}

	// Reserve space for expected number of operands (optimization)
	void reserve(size_t capacity) {
		operands_.reserve(capacity);
		reserved_capacity_ = capacity;
	}

	// Add operands from vector and return the start index (for backward compatibility)
	size_t addOperands(std::vector<IrOperand>&& operands) {
		size_t start_index = operands_.size();
		for (auto&& op : operands) {
			operands_.push_back(std::move(op));
		}
		return start_index;
	}

	// Add single operand and return its index (for builder pattern)
	size_t addOperand(IrOperand&& operand) {
		size_t index = operands_.size();
		operands_.push_back(std::move(operand));
		return index;
	}

	// Get operand by global index
	const IrOperand& getOperand(size_t index) const {
		return operands_[index];
	}

	// Get total number of operands stored
	size_t totalOperands() const {
		return operands_.size();
	}

	// Get reserved capacity
	size_t reservedCapacity() const {
		return reserved_capacity_;
	}

	// Get actual capacity
	size_t actualCapacity() const {
		return operands_.capacity();
	}

	// Clear all operands (useful for testing)
	void clear() {
		operands_.clear();
		reserved_capacity_ = 0;
	}

	// Print statistics about operand storage
	void printStats() const {
		printf("\n=== GlobalOperandStorage Statistics ===\n");
		printf("Reserved capacity: %zu operands\n", reserved_capacity_);
		printf("Actual used:       %zu operands\n", operands_.size());
		printf("Vector capacity:   %zu operands\n", operands_.capacity());
		if (reserved_capacity_ > 0) {
			double usage_percent = (operands_.size() * 100.0) / reserved_capacity_;
			printf("Usage:             %.1f%% of reserved\n", usage_percent);
			if (operands_.size() > reserved_capacity_) {
				printf("WARNING: Exceeded reserved capacity by %zu operands\n",
					   operands_.size() - reserved_capacity_);
			}
		}
		printf("========================================\n\n");
	}

private:
	GlobalOperandStorage() = default;

	// Using vector for better performance with reserve()
	std::vector<IrOperand> operands_;
	size_t reserved_capacity_ = 0;
};

// ============================================================================
// Global TempVar Metadata Storage (Option 2 Implementation)
// ============================================================================
// Stores value category and lvalue information for all TempVars
// Uses sparse storage - only TempVars with metadata are stored
// ============================================================================
class GlobalTempVarMetadataStorage {
public:
	static GlobalTempVarMetadataStorage& instance() {
		static GlobalTempVarMetadataStorage storage;
		return storage;
	}

	// Set metadata for a TempVar
	void setMetadata(const TempVar& temp, TempVarMetadata metadata) {
		metadata_[temp.var_number] = std::move(metadata);
	}

	// Get metadata for a TempVar (returns default if not found)
	TempVarMetadata getMetadata(const TempVar& temp) const {
		auto it = metadata_.find(temp.var_number);
		if (it != metadata_.end()) {
			return it->second;
		}
		// Default: prvalue with no lvalue info
		return TempVarMetadata::makePRValue();
	}

	// Check if a TempVar has metadata
	bool hasMetadata(const TempVar& temp) const {
		return metadata_.find(temp.var_number) != metadata_.end();
	}

	// Check if a TempVar is an lvalue
	bool isLValue(const TempVar& temp) const {
		auto it = metadata_.find(temp.var_number);
		return it != metadata_.end() && it->second.category == ValueCategory::LValue;
	}

	// Check if a TempVar is an xvalue
	bool isXValue(const TempVar& temp) const {
		auto it = metadata_.find(temp.var_number);
		return it != metadata_.end() && it->second.category == ValueCategory::XValue;
	}

	// Check if a TempVar is a prvalue
	bool isPRValue(const TempVar& temp) const {
		auto it = metadata_.find(temp.var_number);
		return it == metadata_.end() || it->second.category == ValueCategory::PRValue;
	}

	// Get lvalue info if available
	std::optional<LValueInfo> getLValueInfo(const TempVar& temp) const {
		auto it = metadata_.find(temp.var_number);
		if (it != metadata_.end()) {
			return it->second.lvalue_info;
		}
		return std::nullopt;
	}

	// Clear all metadata (useful for testing and between compilation units)
	void clear() {
		metadata_.clear();
	}

	// Clear metadata for a single TempVar (reset to default PRValue state)
	void clearEntry(size_t var_number) {
		metadata_.erase(var_number);
	}

	// Get statistics
	size_t size() const {
		return metadata_.size();
	}

	// Print statistics
	void printStats() const {
		FLASH_LOG_FORMAT(General, Debug,
						 "TempVar metadata entries: {}", metadata_.size());

		size_t lvalue_count = 0;
		size_t xvalue_count = 0;
		size_t prvalue_count = 0;

		for (const auto& [var_num, meta] : metadata_) {
			switch (meta.category) {
			case ValueCategory::LValue:
				++lvalue_count;
				break;
			case ValueCategory::XValue:
				++xvalue_count;
				break;
			case ValueCategory::PRValue:
				++prvalue_count;
				break;
			}
		}

		FLASH_LOG_FORMAT(General, Debug,
						 "  LValues: {}, XValues: {}, PRValues: {}",
						 lvalue_count, xvalue_count, prvalue_count);
	}

private:
	GlobalTempVarMetadataStorage() = default;

	// Map from TempVar number to metadata
	// Using unordered_map for O(1) lookup and sparse storage
	std::unordered_map<size_t, TempVarMetadata> metadata_;
};

// ============================================================================
// TempVar convenience methods for metadata access
// ============================================================================
// These methods are defined here (after GlobalTempVarMetadataStorage)
// to avoid forward declaration issues
// ============================================================================

inline void setTempVarMetadata(const TempVar& temp, TempVarMetadata meta) {
	GlobalTempVarMetadataStorage::instance().setMetadata(temp, std::move(meta));
}

inline TempVarMetadata getTempVarMetadata(const TempVar& temp) {
	return GlobalTempVarMetadataStorage::instance().getMetadata(temp);
}

inline bool isTempVarLValue(const TempVar& temp) {
	return GlobalTempVarMetadataStorage::instance().isLValue(temp);
}

inline bool isTempVarXValue(const TempVar& temp) {
	return GlobalTempVarMetadataStorage::instance().isXValue(temp);
}

inline bool isTempVarPRValue(const TempVar& temp) {
	return GlobalTempVarMetadataStorage::instance().isPRValue(temp);
}

inline std::optional<LValueInfo> getTempVarLValueInfo(const TempVar& temp) {
	return GlobalTempVarMetadataStorage::instance().getLValueInfo(temp);
}

// Check if a TempVar is a true reference (has is_address flag set and is NOT address-only)
inline bool isTempVarReference(const TempVar& temp) {
	auto meta = GlobalTempVarMetadataStorage::instance().getMetadata(temp);
	return meta.is_address && !meta.holds_address_only && (meta.category == ValueCategory::LValue || meta.category == ValueCategory::XValue);
}

// Get the value type of a reference TempVar (returns Invalid if not a reference)
inline TypeCategory getTempVarValueType(const TempVar& temp) {
	auto meta = GlobalTempVarMetadataStorage::instance().getMetadata(temp);
	return meta.valueType();
}

// Check if a TempVar holds an address-only value (from AddressOf/AddressOfMember)
inline bool isTempVarAddressOnly(const TempVar& temp) {
	auto meta = GlobalTempVarMetadataStorage::instance().getMetadata(temp);
	return meta.holds_address_only;
}

// ============================================================================
// RVO/NRVO (Return Value Optimization) helper functions
// ============================================================================

// Check if a TempVar is eligible for RVO (mandatory C++17 copy elision)
inline bool isTempVarRVOEligible(const TempVar& temp) {
	auto meta = GlobalTempVarMetadataStorage::instance().getMetadata(temp);
	return meta.eligible_for_rvo && meta.category == ValueCategory::PRValue;
}

inline bool isTempVarConstructedInReturnSlot(const TempVar& temp) {
	auto meta = GlobalTempVarMetadataStorage::instance().getMetadata(temp);
	return meta.constructed_in_return_slot;
}

// Check if a TempVar is eligible for NRVO (named return value optimization)
inline bool isTempVarNRVOEligible(const TempVar& temp) {
	auto meta = GlobalTempVarMetadataStorage::instance().getMetadata(temp);
	return meta.eligible_for_nrvo;
}

// Mark a TempVar as being returned from a function (for RVO/NRVO analysis)
inline void markTempVarAsReturnValue(const TempVar& temp) {
	auto meta = GlobalTempVarMetadataStorage::instance().getMetadata(temp);
	meta.is_return_value = true;
	GlobalTempVarMetadataStorage::instance().setMetadata(temp, std::move(meta));
}

// Get the value size in bits of a reference TempVar (returns 0 if not a reference)
inline int getTempVarValueSizeBits(const TempVar& temp) {
	auto meta = GlobalTempVarMetadataStorage::instance().getMetadata(temp);
	return meta.value_size_bits.value;
}

// Check if a TempVar is an rvalue reference
inline bool isTempVarRValueReference(const TempVar& temp) {
	auto meta = GlobalTempVarMetadataStorage::instance().getMetadata(temp);
	return meta.is_rvalue_reference;
}

// Helper to create a TempVar with lvalue metadata
inline TempVar makeLValueTempVar(TempVar temp, LValueInfo lv_info) {
	setTempVarMetadata(temp, TempVarMetadata::makeLValue(std::move(lv_info), TypeCategory::Invalid, 0));
	return temp;
}

// Helper to create a TempVar with xvalue metadata
inline TempVar makeXValueTempVar(TempVar temp, LValueInfo lv_info) {
	setTempVarMetadata(temp, TempVarMetadata::makeXValue(std::move(lv_info), TypeCategory::Invalid, 0));
	return temp;
}

// Helper to create a TempVar with prvalue metadata
inline TempVar makePRValueTempVar(TempVar temp) {
	setTempVarMetadata(temp, TempVarMetadata::makePRValue());
	return temp;
}

class OperandStorage {
public:
	OperandStorage() : start_index_(0), count_(0) {}

	// Constructor from vector (move semantics) - for backward compatibility
	explicit OperandStorage(std::vector<IrOperand>&& operands)
		: count_(operands.size()) {
		if (count_ > 0) {
			start_index_ = GlobalOperandStorage::instance().addOperands(std::move(operands));
		} else {
			start_index_ = 0;
		}
	}

	// Add operand directly (for builder pattern)
	void addOperand(IrOperand&& operand) {
		if (count_ == 0) {
			// First operand - record the start index
			start_index_ = GlobalOperandStorage::instance().addOperand(std::move(operand));
		} else {
			// Subsequent operands - they should be contiguous
			GlobalOperandStorage::instance().addOperand(std::move(operand));
		}
		++count_;
	}

	// Reserve space (no-op for chunked storage, but kept for API compatibility)
	void reserve([[maybe_unused]] size_t capacity) {
		// No-op: deque doesn't need reservation
	}

	// Get operand count
	size_t size() const {
		return count_;
	}

	// Access operand by index
	const IrOperand& operator[](size_t index) const {
		return GlobalOperandStorage::instance().getOperand(start_index_ + index);
	}

	// Safe access with optional
	std::optional<IrOperand> getSafe(size_t index) const {
		return index < count_
				   ? std::optional<IrOperand>{(*this)[index]}
				   : std::optional<IrOperand>{};
	}

private:
	size_t start_index_;	 // Index into global storage
	size_t count_;		   // Number of operands
};

#endif

// ============================================================================
// Typed IR Operand Structures
// ============================================================================

// Discriminator that records whether a TempVar slot holds a data value or a
// 64-bit address.  Used by handleVariableDecl to decide MOV vs LEA without
// relying on a size/type heuristic.
enum class ValueStorage : uint8_t {
	ContainsData,		  // slot holds a value; reference binding must LEA or materialise
	ContainsAddress,	 // slot holds address of existing object; reference binding must MOV
};

// Typed value - combines IrValue with its type information
struct TypedValue {
	SizeInBits size_in_bits;	 // was: int size_in_bits = 0
	IrValue value;		   // 32 bytes (variant)
	ReferenceQualifier ref_qualifier = ReferenceQualifier::None;	 // None, LValueReference (&), or RValueReference (&&)
	bool is_signed = false;		// True for signed types (use MOVSX), false for unsigned (use MOVZX)
	TypeIndex type_index{};	// Index into gTypeInfo for struct/enum types (0 = not set)
	PointerDepth pointer_depth = PointerDepth{};	 // Number of pointer indirection levels (0 = not a pointer, 1 = T*, 2 = T**, etc.)
	CVQualifier cv_qualifier = CVQualifier::None;  // CV qualifier for references (const, volatile, etc.)
	IrType ir_type = IrType::Void;  // Runtime representation type (authoritative for IR/codegen)

	// Helper methods for reference checks
	bool is_reference() const { return ref_qualifier != ReferenceQualifier::None; }
	bool is_rvalue_reference() const { return ref_qualifier == ReferenceQualifier::RValueReference; }
	bool is_lvalue_reference() const { return ref_qualifier == ReferenceQualifier::LValueReference; }
	TypeCategory category() const {
		return type_index.category();
	}
	TypeCategory typeEnum() const { return category(); }

	// Atomically update the semantic type, always stamping the new TypeCategory into
	// type_index (overrides any pre-existing category so callers like setType(ULL) on
	// an enum-typed value don't leave TypeCategory::Enum behind).  Also keeps ir_type
	// and is_signed in sync so effectiveIrType()/is_signed are authoritative.
	// Preserves type_index.index_ (struct/enum gTypeInfo identity).
	void setType(TypeCategory cat) noexcept {
		type_index = type_index.withCategory(cat);
		ir_type = toIrType(cat);
		is_signed = isSignedType(cat);
	}

	// Returns the effective runtime representation type.
	IrType effectiveIrType() const {
		if (ir_type != IrType::Void || category() == TypeCategory::Void)
			return ir_type;
		return toIrType(category());
	}

	// Storage discriminator: records whether `value` holds a data value or a
	// 64-bit address.
	ValueStorage storage = ValueStorage::ContainsData;
};

// Format a local identity using its display name for IR output. The id remains
// the identity; this spelling is only a per-function debug label.
inline void appendLocalVarName(
	std::ostringstream& oss,
	LocalVarId id,
	std::span<const StringHandle> local_debug_names) {
	if (id.value != 0 && id.value <= local_debug_names.size() &&
		local_debug_names[id.value - 1].isValid()) {
		oss << StringTable::getStringView(local_debug_names[id.value - 1]);
	} else {
		oss << '#' << id.value;
	}
}

inline void printIrValue(
	std::ostringstream& oss,
	const IrValue& value,
	std::span<const StringHandle> local_debug_names) {
	if (const auto* integer_literal = std::get_if<unsigned long long>(&value)) {
		oss << *integer_literal;
	} else if (const auto* float_literal = std::get_if<double>(&value)) {
		oss << *float_literal;
	} else if (const auto* temp = std::get_if<TempVar>(&value)) {
		oss << '%' << temp->var_number;
	} else if (const auto* name = std::get_if<StringHandle>(&value)) {
		oss << '%' << StringTable::getStringView(*name);
	} else if (const auto* local_id = std::get_if<LocalVarId>(&value)) {
		oss << '%';
		appendLocalVarName(oss, *local_id, local_debug_names);
	} else {
		throw InternalError("Unsupported IrValue alternative in IR formatter");
	}
}

// Helper function to print TypedValue
inline void printTypedValue(
	std::ostringstream& oss,
	const TypedValue& typedValue,
	std::span<const StringHandle> local_debug_names) {
	printIrValue(oss, typedValue.value, local_debug_names);
}

// Binary operations (Add, Subtract, Multiply, Divide, comparisons, etc.)
struct BinaryOp {
	TypedValue lhs;		// 40 bytes (value + type)
	TypedValue rhs;		// 40 bytes
	IrValue result;		// 32 bytes (changed from TempVar to support both temps and variables)
};

// Conditional branch (If)
struct CondBranchOp {
	StringHandle label_true;	 // Pure StringHandle
	StringHandle label_false;	  // Pure StringHandle
	TypedValue condition;			  // 40 bytes (value + type)

	// Helper methods
	StringHandle getLabelTrue() const {
		return label_true;
	}

	StringHandle getLabelFalse() const {
		return label_false;
	}
};

// Function call
enum class IrCallFlowFlags : uint8_t {
	None = 0,
	NoNormalReturn = 1u << 0,
	NoThrow = 1u << 1,
};

constexpr IrCallFlowFlags operator|(IrCallFlowFlags lhs, IrCallFlowFlags rhs) {
	return static_cast<IrCallFlowFlags>(static_cast<uint8_t>(lhs) | static_cast<uint8_t>(rhs));
}

constexpr uint8_t operator|(uint8_t lhs, IrCallFlowFlags rhs) {
	return static_cast<uint8_t>(lhs | static_cast<uint8_t>(rhs));
}

constexpr uint8_t& operator|=(uint8_t& lhs, IrCallFlowFlags rhs) {
	lhs = lhs | rhs;
	return lhs;
}

inline uint8_t functionCallFlowFlags(const FunctionDeclarationNode& function) {
	return static_cast<uint8_t>((function.is_noreturn() ? static_cast<uint8_t>(IrCallFlowFlags::NoNormalReturn) : 0) |
		(function.is_noexcept() ? static_cast<uint8_t>(IrCallFlowFlags::NoThrow) : 0));
}

struct CallOp {
	StringHandle function_name;	// Pure StringHandle
	std::vector<TypedValue> args;		  // 24 bytes (using TypedValue instead of CallArg)
	TempVar result;					   // 4 bytes
	SizeInBits return_size_in_bits;				// 4 bytes
	SizeInBits referenced_value_size_in_bits{}; // Referenced object size for T&/T&& returns
	TypeIndex return_type_index{};	   // TypeCategory embedded; replaces Type return_type
	uint8_t control_flow_flags = static_cast<uint8_t>(IrCallFlowFlags::None);

	TypeCategory returnType() const { return return_type_index.category(); }
	bool is_member_function = false;		 // 1 byte
	bool is_variadic = false;			  // 1 byte
	size_t fixed_argument_count = 0;
	bool is_indirect_call = false;		   // 1 byte - True if calling through function pointer/reference
	bool returns_reference = false;		// 1 byte - True if function returns T& or T&&
	bool returns_rvalue_reference = false; // 1 byte - True if function returns T&&
	bool returns_pointer = false; // Pointer prvalue, including pointers to nominal types and pointers to members
	std::optional<TempVar> return_slot;	// Optional temp var representing the return slot location
	std::optional<LocalVarId> result_destination;	// Direct object result for guaranteed copy elision
	bool result_to_hidden_return_slot = false;	// Aggregate result is constructed in our own hidden return slot

	// Helper to get function_name as StringHandle
	StringHandle getFunctionName() const {
		return function_name;
	}
	bool hasNormalReturn() const {
		return (control_flow_flags & static_cast<uint8_t>(IrCallFlowFlags::NoNormalReturn)) == 0;
	}
	bool mayThrow() const {
		return (control_flow_flags & static_cast<uint8_t>(IrCallFlowFlags::NoThrow)) == 0;
	}
	void applyFunctionControlFlow(const FunctionDeclarationNode& function) {
		control_flow_flags = functionCallFlowFlags(function);
	}

	// Helper to check if using hidden return parameter for RVO
	// Returns true if return_slot is set (instead of duplicating this as a separate bool)
	bool usesReturnSlot() const {
		return return_slot.has_value();
	}
	// Void pointers carry a sized value despite their Void base category.
	bool returnsValuelessVoid() const {
		return returnType() == TypeCategory::Void && !returns_reference &&
			!(return_size_in_bits.is_set() && return_size_in_bits.value > 0);
	}

};

// Member access (load member from struct/class)
struct MemberLoadOp {
	TypedValue result;							  // The loaded member value (type, size, result_var)
	std::variant<StringHandle, TempVar, LocalVarId> object; // Base object instance
	StringHandle member_name;						  // Which member to access
	int offset;									 // Byte offset in struct
	const TypeInfo* struct_type_info;				  // Parent struct type (nullptr if not available)
	CVReferenceQualifier ref_qualifier = CVReferenceQualifier::None; // Member declaration reference qualifier (not access kind)
	bool is_pointer_to_member = false;			   // True if accessing through pointer (ptr->member), false for direct (obj.member)
	bool is_array_member = false;				  // True when the member is an array; its address must be preserved
	std::optional<size_t> bitfield_width;			  // Width in bits for bitfield members
	size_t bitfield_bit_offset = 0;					// Bit offset within the storage unit for bitfield members

	bool is_reference() const { return ref_qualifier != CVReferenceQualifier::None; }
	bool is_rvalue_reference() const { return ref_qualifier == CVReferenceQualifier::RValueReference; }
	bool is_lvalue_reference() const { return ref_qualifier == CVReferenceQualifier::LValueReference; }
};

// Member store (store value to struct/class member)
struct MemberStoreOp {
	TypedValue value;							   // Value to store (type, size, value_var)
	std::variant<StringHandle, TempVar, LocalVarId> object; // Target object instance
	StringHandle member_name;						  // Which member to store to
	int offset;									 // Byte offset in struct
	const TypeInfo* struct_type_info;				  // Parent struct type (nullptr if not available)
	CVReferenceQualifier ref_qualifier = CVReferenceQualifier::None; // Member declaration reference qualifier (not access kind)
	StringHandle vtable_symbol;		// For vptr initialization - stores vtable symbol name
	StringHandle virtual_base_table_symbol;	// For hidden virtual-base table initialization
	TemplateVector<int32_t, 1> virtual_base_table_offsets;
	bool is_pointer_to_member = false;			   // True if accessing through pointer (ptr->member), false for direct (obj.member)
	std::optional<size_t> bitfield_width;			  // Width in bits for bitfield members
	size_t bitfield_bit_offset = 0;					// Bit offset within the storage unit for bitfield members

	bool is_reference() const { return ref_qualifier != CVReferenceQualifier::None; }
	bool is_rvalue_reference() const { return ref_qualifier == CVReferenceQualifier::RValueReference; }
	bool is_lvalue_reference() const { return ref_qualifier == CVReferenceQualifier::LValueReference; }
};

// Label definition
struct LabelOp {
	StringHandle label_name;	 // Pure StringHandle

	// Helper to get label_name as StringHandle
	StringHandle getLabelName() const {
		return label_name;
	}
};

// Unconditional branch
struct BranchOp {
	StringHandle target_label;  // Pure StringHandle

	// Helper to get target_label as StringHandle
	StringHandle getTargetLabel() const {
		return target_label;
	}
};

// Return statement
struct ReturnOp {
	std::optional<IrValue> return_value;	 // ~40 bytes
	TypeIndex return_type_index{};		   // TypeCategory embedded; replaces optional<Type> return_type; category() != Invalid means non-void
	int return_size = 0;					 // 4 bytes
	ValueStorage return_storage = ValueStorage::ContainsData;
	bool reuses_return_slot = false;

	TypeCategory returnType() const { return return_type_index.category(); }
};

// Array access (load element from array)
struct ArrayAccessOp {
	TempVar result;			// Result temp var
	TypeIndex element_type_index{};	// Element type (TypeCategory embedded)
	TypeCategory elementType() const { return element_type_index.category(); }
	PointerDepth element_pointer_depth = PointerDepth{};  // Pointer levels of the selected element object
	int element_size_in_bits = 0;	  // Element size
	std::variant<StringHandle, TempVar, LocalVarId> array;  // Array (StringHandle for variables, TempVar for temporaries)
	TypedValue index;		  // Index value (type + value)
	int64_t member_offset = 0;	   // Offset in bytes for member arrays (0 for non-member)
	bool base_holds_address = false;	  // True when the base operand holds an address; false when it names inline storage.
};

// Array store (store value to array element)
struct ArrayStoreOp {
	TypeIndex element_type_index{};	// Element type (TypeCategory embedded)
	TypeCategory elementType() const { return element_type_index.category(); }
	int element_size_in_bits = 0;	  // Element size
	std::variant<StringHandle, TempVar, LocalVarId> array;  // Array (StringHandle for variables, TempVar for temporaries)
	TypedValue index;		  // Index value (type + value)
	TypedValue value;		  // Value to store
	int64_t member_offset = 0;	   // Offset in bytes for member arrays (0 for non-member)
	bool base_holds_address = false;	  // True when the base operand holds an address; false when it names inline storage.
};

// Array element address (get address without loading)
struct ArrayElementAddressOp {
	TempVar result;			// Result temp var (pointer to element)
	TypeIndex element_type_index{};	// Element type (TypeCategory embedded)
	TypeCategory elementType() const { return element_type_index.category(); }
	int element_size_in_bits = 0;	  // Element size
	std::variant<StringHandle, TempVar, LocalVarId> array;  // Array (StringHandle for variables, TempVar for temporaries)
	TypedValue index;		  // Index value (type + value)
	bool base_holds_address = false;	  // True when the base operand holds an address; false when it names inline storage.
};

// Address-of operator (&x)
struct AddressOfOp {
	TempVar result;								  // Result temp var (pointer)
	TypedValue operand;							  // Variable or temp to take address of (with full type info)
};

// AddressOf for struct member (&obj.member)
struct AddressOfMemberOp {
	TempVar result;			// Result temp var (pointer to member)
	StringHandle base_object;	  // Base object (variable name)
	int member_offset = 0;	   // Byte offset of member in struct
	TypeIndex member_type_index{};	   // Type of the member (TypeCategory embedded)
	TypeCategory memberType() const { return member_type_index.category(); }
	int member_size_in_bits = 0;	 // Size of member
};

// One-pass address computation for complex expressions (&arr[i].member1.member2)
struct ComputeAddressOp {
	TempVar result;								  // Result temporary variable

	// Base address (one of these)
	std::variant<StringHandle, TempVar, LocalVarId> base;		  // Variable name or temp
	ValueStorage base_storage = ValueStorage::ContainsData; // Whether the base names storage or contains an address

	// Array indexing (optional, can have multiple for nested arrays)
	struct ArrayIndex {
		std::variant<unsigned long long, TempVar, StringHandle, LocalVarId> index;
		SizeInBits element_size_bits;				  // Size of array element
		TypeIndex index_type_index{};				  // Type of the index (for proper sign extension; TypeCategory embedded)
		TypeCategory indexType() const { return index_type_index.category(); }
		SizeInBits index_size_bits;					// Size of the index in bits
	};
	std::vector<ArrayIndex> array_indices;

	// Member offset accumulation (for chained member access)
	int total_member_offset = 0;					 // Sum of all member offsets

	TypeIndex result_type_index{};				   // Type of final address (TypeCategory embedded)
	TypeCategory resultType() const { return result_type_index.category(); }
	SizeInBits result_size_bits;							 // Size in bits
};

// Runtime derived-to-virtual-base adjustment. The source is either an object
// address (source_is_address=true) or an already-valued pointer. The backend
// obtains the object-dependent displacement from the source type's vtable or
// hidden virtual-base table.
struct VirtualBaseAdjustOp {
	TempVar result;
	std::variant<StringHandle, TempVar, LocalVarId> source;
	bool source_is_address = false;
	TypeIndex source_type_index{};
	TypeIndex target_type_index{};
	size_t virtual_base_index = 0;
	// The producer resolved the base subobject when choosing a member call.
	enum class BaseResolution : uint8_t { Checked, MemberReceiver } base_resolution = BaseResolution::Checked;
};

// Dereference operator (*ptr)
struct DereferenceOp {
	TempVar result;								  // Result temp var
	TypedValue pointer;							  // Pointer to dereference (with full type info including pointer_depth)
};

// Dereference store operator (*ptr = value)
struct DereferenceStoreOp {
	TypedValue value;								// Value to store
	TypedValue pointer;							  // Pointer to store through (with full type info including pointer_depth)
};

inline constexpr std::string_view kMsvcMostDerivedConstructorParameter = "__flashcpp_ctor_most_derived";

// Constructor call (invoke constructor on object)
struct ConstructorCallOp {
	TypeIndex target_type_index{};				  // Authoritative constructed type identity
	std::variant<StringHandle, TempVar, LocalVarId> object;	// Object instance ('this' or temp)
	std::vector<TypedValue> arguments;			   // Constructor arguments
	const ConstructorDeclarationNode* resolved_constructor = nullptr;
	bool use_return_slot = false;					  // True if constructing into caller's return slot (RVO or NRVO)
	std::optional<int> return_slot_offset;		   // Stack offset of return slot (for RVO)
	bool is_heap_allocated = false;					// True if object is at pointer location (new/placement new), false for stack objects (RVO/member init)
	std::optional<size_t> array_index;			   // For array element construction: index of element to construct
	int base_class_offset = 0;					   // Offset to add to 'this' pointer when calling base class constructors in multiple inheritance
	int source_base_class_offset = 0;				  // Offset to add to the first by-address source argument when forwarding a base subobject from another object
	bool call_base_object_variant = false;
	bool forwards_msvc_most_derived = false;
};

// Destructor call (invoke destructor on object)
struct DestructorCallOp {
	StringHandle struct_name;						  // Pure StringHandle
	std::variant<StringHandle, TempVar, LocalVarId> object;		// Object instance ('this' or temp)
	bool object_is_pointer = false;					// True if object holds a pointer (heap-allocated)
	int base_class_offset = 0;						 // Offset to the base subobject being destroyed
	bool call_base_object_variant = false;	 // True for base-subobject destruction; complete objects own the virtual bases
};

// Virtual function call through vtable
struct VirtualCallOp {
	uint8_t control_flow_flags = static_cast<uint8_t>(IrCallFlowFlags::None);
	bool hasNormalReturn() const {
		return (control_flow_flags & static_cast<uint8_t>(IrCallFlowFlags::NoNormalReturn)) == 0;
	}
	bool mayThrow() const {
		return (control_flow_flags & static_cast<uint8_t>(IrCallFlowFlags::NoThrow)) == 0;
	}
	TypedValue result;							   // Return value (type, size, and result temp var)
	TypeIndex object_type_index{};				   // Type of the object (TypeCategory embedded)
	TypeCategory objectType() const { return object_type_index.category(); }
	int object_size;								 // Size of object in bits
	std::variant<StringHandle, TempVar, LocalVarId> object;	// Object instance ('this')
	int vtable_index;								// Index into vtable
	std::vector<TypedValue> arguments;			   // Call arguments
	bool is_pointer_access = false;					// True if object is a pointer (ptr->method)
	bool returns_reference = false;					// True if function returns T& or T&&
	bool returns_rvalue_reference = false;		   // True if function returns T&&
	SizeInBits referenced_value_size_in_bits{};		// Referenced object size for T&/T&& returns
	std::optional<TempVar> return_slot;				// Optional temp var representing the return slot location
	std::optional<LocalVarId> result_destination;	// Caller object receiving the return slot directly
	bool result_to_hidden_return_slot = false;		// Aggregate result is constructed in our own hidden return slot

	// Returns true if the aggregate return uses a hidden slot pointer in argument
	// position zero ('this' shifts to position one), matching CallOp/IndirectCallOp
	bool usesReturnSlot() const {
		return return_slot.has_value();
	}
};

// String literal
struct StringLiteralOp {
	std::variant<StringHandle, TempVar, LocalVarId> result;	// Result variable
	std::string_view content;						  // String content
};

// Stack allocation
struct StackAllocOp {
	std::variant<StringHandle, TempVar, LocalVarId> result;	// Result variable
	TypeIndex type_index{};	// TypeCategory embedded; replaces Type type
	SizeInBits size_in_bits = SizeInBits{0};							 // Size in bits
	TypeCategory opType() const { return type_index.category(); }
};

// Assignment operation
// NOTE: There is no separate StoreOp - AssignmentOp handles both direct assignment and
// indirect stores (assignment through pointers). Use is_pointer_store=true for indirect stores.
// This design keeps the IR simpler while supporting:
// 1. Direct assignment: x = 5 (lhs is variable/tempvar)
// 2. Assignment through pointer: *ptr = 5 (lhs is pointer, is_pointer_store=true)
// 3. Reference member assignment: obj.ref = 5 (loads ref pointer, then stores through it)
struct AssignmentOp {
	std::variant<StringHandle, TempVar, LocalVarId> result;	// Result variable (usually same as lhs)
	TypedValue lhs;								   // Left-hand side (destination)
	TypedValue rhs;								   // Right-hand side (source)
	bool is_pointer_store = false;					   // True if lhs is a pointer and we should store through it
	bool dereference_rhs_references = true;			// True if RHS references should be dereferenced (default), false to just copy the pointer
	bool propagate_rhs_address_metadata = false;	// True when an explicit address copy must preserve indirect storage metadata
};

enum class LoopConstructKind : uint8_t {
	Iteration,
	Switch
};

// Loop begin (marks a breakable construct with labels for break/continue)
struct LoopBeginOp {
	StringHandle loop_start_label;					   // Label for loop start
	StringHandle loop_end_label;						 // Label for break
	StringHandle loop_increment_label;				   // Label for continue
	LoopConstructKind kind = LoopConstructKind::Iteration;
};

// Function parameter information
struct FunctionParam {
	SizeInBits size_in_bits = SizeInBits{0};
	PointerDepth pointer_depth = PointerDepth{};
	StringHandle name;  // Pure StringHandle
	CVReferenceQualifier ref_qualifier = CVReferenceQualifier::None;
	CVQualifier cv_qualifier = CVQualifier::None;
	TypeIndex type_index{};	// TypeCategory embedded; replaces Type type
	TypeCategory paramType() const { return type_index.category(); }

	// Helper to get name as StringHandle
	StringHandle getName() const {
		return name;
	}

	bool is_reference() const { return ref_qualifier != CVReferenceQualifier::None; }
	bool is_rvalue_reference() const { return ref_qualifier == CVReferenceQualifier::RValueReference; }
	bool is_lvalue_reference() const { return ref_qualifier == CVReferenceQualifier::LValueReference; }
};

// Function declaration
// Most function declarations originate from an AST root that semantic analysis
// normalized before IR generation.  A trivial default constructor is the one
// intentional exception: codegen synthesizes its complete body directly from
// a sema-normalized StructTypeInfo and there is no constructor AST root to
// normalize.  Keep that distinction explicit instead of overloading
// AstOwnershipPhase for a non-AST artifact.
enum class IrFunctionLifecycle : uint8_t {
	SemaNormalizedAst,
	CodegenSyntheticTrivialConstructor,
	CodegenSyntheticDestructor,
	CodegenSyntheticDeletingDestructor,
};

struct FunctionDeclOp {
	IrFunctionLifecycle lifecycle = IrFunctionLifecycle::SemaNormalizedAst;
	SizeInBits return_size_in_bits;
	PointerDepth return_pointer_depth = PointerDepth{};
	TypeIndex return_type_index{};  // TypeCategory embedded; replaces Type return_type

	TypeCategory returnType() const { return return_type_index.category(); }
	bool returns_reference = false;	// True if function returns a reference (T& or T&&)
	bool returns_rvalue_reference = false;  // True if function returns an rvalue reference (T&&)
	bool returns_member_pointer = false;  // True if function returns a pointer-to-member in any declarator projection
	StringHandle function_name;	// Pure StringHandle
	StringHandle struct_name;  // Empty for non-member functions
	Linkage linkage = Linkage::None;
	bool is_variadic = false;
	bool has_hidden_return_param = false;  // True if function uses hidden return parameter (struct return)
	bool is_inline = false;	// True if the function has C++ vague linkage (inline, in-class, template, constexpr)
	bool is_static_member = false;  // True if this is a static member function (no 'this' pointer)
	bool is_noexcept = false;  // True if function is declared noexcept
	bool returns_this = false;  // MSVC constructors return their receiver at the ABI boundary
	StringHandle mangled_name;  // Pure StringHandle
	std::vector<FunctionParam> parameters;
	int temp_var_stack_bytes = 0;  // Total stack space needed for TempVars (set after function body is processed)

	// Helper methods
	StringHandle getFunctionName() const {
		return function_name;
	}

	StringHandle getStructName() const {
		return struct_name;
	}

	StringHandle getMangledName() const {
		return mangled_name;
	}
};

// Unary operations (Negate, LogicalNot, BitwiseNot)
struct UnaryOp {
	TypedValue value;	  // 40 bytes
	TempVar result;		// 4 bytes
};

// Helper function to format unary operations for IR output
inline std::string formatUnaryOp(
	const char* op_name,
	const UnaryOp& op,
	std::span<const StringHandle> local_debug_names) {
	std::ostringstream oss;

	// Result variable
	oss << '%' << op.result.var_number << " = " << op_name << " ";

	// Type and size
	if (const TypeInfo* type_info = findNativeType(op.value.category())) {
		oss << type_info->name();
	}
	oss << op.value.size_in_bits << " ";

	// Operand value
	if (const auto* temp_var = std::get_if<TempVar>(&op.value.value)) {
		oss << '%' << temp_var->var_number;
	} else if (const auto* string_ptr = std::get_if<StringHandle>(&op.value.value)) {
		oss << '%' << StringTable::getStringView(*string_ptr);
	} else if (const auto* local_id = std::get_if<LocalVarId>(&op.value.value)) {
		oss << '%';
		appendLocalVarName(oss, *local_id, local_debug_names);
	} else if (const auto* ull_val = std::get_if<unsigned long long>(&op.value.value)) {
		oss << *ull_val;
	}

	return oss.str();
}

// Type conversion operations (SignExtend, ZeroExtend, Truncate)
struct ConversionOp {
	TypedValue from;	 // 40 bytes (source type, size, and value)
	TypeIndex to_type_index{};  // TypeCategory embedded; replaces Type to_type
	int to_size = 0;	 // 4 bytes
	TempVar result;		// 4 bytes
	TypeCategory toType() const { return to_type_index.category(); }
};

// Global variable load
struct GlobalLoadOp {
	TypedValue result;		   // Result with type, size, and temp var
	StringHandle global_name;  // Pure StringHandle
	bool is_array = false;	   // If true, load address (LEA) instead of value (MOV)

	// Helper to get global_name as StringHandle
	StringHandle getGlobalName() const {
		return global_name;
	}
};

// Function address (get address of a function)
struct FunctionAddressOp {
	TypedValue result;		   // Result with type, size, and temp var (function pointer)
	StringHandle function_name;	// Pure StringHandle
	StringHandle mangled_name;   // Pure StringHandle (optional, for lambdas)

	// Helper methods
	StringHandle getFunctionName() const {
		return function_name;
	}

	StringHandle getMangledName() const {
		return mangled_name;
	}
};

// Starts construction tracking for a local whose initialization may throw.
// The backend reserves a frame flag before evaluating the initializer and
// clears it; MarkConstructed sets it after initialization succeeds.
struct LocalConstructionOp {
	LocalVarId local_id;
};

// Variable declaration (local)
struct VariableDeclOp {
	TypeIndex type_index{};	// TypeCategory embedded; replaces Type type
	SizeInBits size_in_bits = SizeInBits{0};
	SizeInBits referenced_value_size_in_bits{};
	// Frame name: identifies this declaration's storage. A declaration that
	// shadows an outer local of the same spelling gets its own frame name so
	// both objects keep a frame slot.
	StringHandle var_name;
	// Spelling as written, used for diagnostics and debug information.
	StringHandle declared_name;
	// Per-function declaration identity for a named local. Non-zero for a
	// function-local object; zero for entities that have no local id.
	LocalVarId local_id;
	unsigned long long custom_alignment = 0;
	CVReferenceQualifier ref_qualifier = CVReferenceQualifier::None;
	// Cv of a same-type copy source. Only the synthetic throw materialization
	// publishes a non-None value; genuine catch-by-value parameters keep None
	// because their source is the non-const exception lvalue.
	CVQualifier source_cv = CVQualifier::None;
	PointerDepth pointer_depth = PointerDepth{};
	bool is_array = false;
	bool use_copy_constructor = false;
	bool is_nrvo_candidate = false;
	// Array info (if is_array)
	std::optional<TypeIndex> array_element_type_index;
	std::optional<int> array_element_size;
	std::optional<size_t> array_count;
	// Initializer (if present)
	std::optional<TypedValue> initializer;

	// Helper to get var_name as string_view
	std::string_view getVarName() const {
		return StringTable::getStringView(var_name);
	}

	bool is_reference() const { return ref_qualifier != CVReferenceQualifier::None; }
	bool is_rvalue_reference() const { return ref_qualifier == CVReferenceQualifier::RValueReference; }
	bool is_lvalue_reference() const { return ref_qualifier == CVReferenceQualifier::LValueReference; }
	TypeCategory opType() const { return type_index.category(); }
};

// Global variable declaration
// One absolute-address data relocation for an aggregate initializer element,
// placed at a byte offset from the global symbol's start. Aggregate pointer
// arrays (`int (*a[2])(int) = {&f,&g};`) store one relocation per element.
// `addend` is the byte offset of the addressed subobject within `target`
// (`values + 1`, `&values[i]`, `&s.member`). ELF records it in the RELA addend;
// COFF has no addend field, so the same value is also written in place.
struct DataRelocation {
	uint32_t offset_in_symbol = 0;
	StringHandle target;
	int64_t addend = 0;
};

struct GlobalVariableDeclOp {
	TypeIndex type_index{};	// TypeCategory embedded; replaces Type type
	SizeInBits size_in_bits = SizeInBits{0};			 // Size of one element in bits
	StringHandle var_name;  // Pure StringHandle
	bool is_initialized = false;
	size_t element_count = 1;		  // Number of elements (1 for scalars, N for arrays)
	std::vector<char> init_data;	 // Raw bytes for initialized data
	StringHandle reloc_target;	   // If valid, init_data holds zeros and a data relocation (R_X86_64_64) is emitted for this symbol
	int64_t reloc_addend = 0;		 // Byte offset of the addressed subobject within reloc_target
	std::vector<DataRelocation> data_relocations;	 // Per-element absolute relocations for aggregate initializers
	bool is_rodata = false;			// If true, init_data is emitted to .rodata (read-only) instead of .data
	bool is_extern_only = false;	// If true, this is an extern declaration (no local storage allocation)
	GlobalDataSelection selection = GlobalDataSelection::None;	// __declspec(selectany): emit as COMDAT SELECT_ANY
	GlobalDataBinding binding = GlobalDataBinding::External;	// Derived from declaration identity or compiler-generated TU ownership

	// Helper to get var_name as StringHandle
	StringHandle getVarName() const {
		return var_name;
	}
	TypeCategory opType() const { return type_index.category(); }
};

// Heap allocation (new operator)
struct HeapAllocOp {
	TempVar result;				// Result pointer variable
	TypeIndex type_index{};	// TypeCategory embedded; replaces Type type
	int size_in_bytes = 0;
	PointerDepth pointer_depth = PointerDepth{};
	TypeCategory opType() const { return type_index.category(); }
};

inline constexpr int kArrayAllocationCookieSize = 8;

// Heap array allocation (new[] operator)
struct HeapAllocArrayOp {
	TempVar result;				// Result pointer variable
	TypeIndex type_index{};	// TypeCategory embedded; replaces Type type
	int size_in_bytes = 0;
	PointerDepth pointer_depth = PointerDepth{};
	IrValue count;			   // Array element count (TempVar or constant)
	bool needs_cookie = false;   // If true, prepend 8-byte count cookie; result points past cookie
	TypeCategory opType() const { return type_index.category(); }
};

enum class HeapAllocationForm : uint8_t { Scalar, Array };

// Deallocate the original allocation address, including any array cookie.
struct HeapFreeOp {
	IrValue pointer;
	std::variant<unsigned long long, TempVar> allocation_size{0ULL}; // Zero selects unsized deallocation.
	HeapAllocationForm form = HeapAllocationForm::Scalar;
};

// Placement new operator
struct PlacementNewOp {
	TempVar result;				// Result pointer variable
	TypeIndex type_index{};	// TypeCategory embedded; replaces Type type
	int size_in_bytes = 0;
	PointerDepth pointer_depth = PointerDepth{};
	IrValue address;			 // Placement address (TempVar, string_view, or constant)
	TypeCategory opType() const { return type_index.category(); }
};

// Type conversion operations (FloatToInt, IntToFloat, FloatToFloat)
struct TypeConversionOp {
	TempVar result;				// Result variable
	TypedValue from;			 // Source value with type information
	TypeIndex to_type_index{};  // TypeCategory embedded; replaces Type to_type
	SizeInBits to_size_in_bits;		// Target size
	TypeCategory toType() const { return to_type_index.category(); }
};

// RTTI: typeid operation
struct TypeidOp {
	TempVar result;				// Result variable (pointer to type_info)
	std::variant<StringHandle, TempVar, LocalVarId> operand;	 // Type name (StringHandle) or expression (TempVar)
	TypeIndex type_index{};	  // Static type for compile-time RTTI symbol lookup
	// Canonical identity when the legacy TypeIndex cannot name the type_info.
	// Member pointers and callable pointers carry their owner and signature only
	// in the canonical shape, so the writer mangles from this TypeId.
	TypeId canonical_type{};
	bool is_type = false;		  // true if typeid(Type), false if typeid(expr)
};

// RTTI: dynamic_cast operation
struct DynamicCastOp {
	TempVar result;				// Result variable
	TempVar source;				// Source pointer/reference
	TypeIndex source_type_index{};  // Static source class type
	TypeIndex target_type_index{};  // Static target class type
	bool is_reference = false;   // true for references (throws on failure), false for pointers (returns nullptr)
};

// Function pointer call
struct IndirectCallOp {
	TempVar result;					  // Result variable
	std::variant<StringHandle, TempVar, LocalVarId> function_pointer;  // Function pointer variable
	std::vector<TypedValue> arguments;   // Arguments with type information
	SizeInBits return_size_in_bits{};
	SizeInBits referenced_value_size_in_bits{};
	TypeIndex return_type_index{};
	PointerDepth return_pointer_depth = PointerDepth{};
	bool is_variadic = false;
	size_t fixed_argument_count = 0;
	bool use_return_slot = false;
	bool returns_reference = false;
	bool returns_rvalue_reference = false;
	bool returns_member_pointer = false;	// True if the signature returns a pointer-to-member in any declarator projection
	uint8_t control_flow_flags = static_cast<uint8_t>(IrCallFlowFlags::None);
	std::optional<LocalVarId> result_destination;	// Caller object receiving the return slot directly
	bool result_to_hidden_return_slot = false;		// Aggregate result is constructed in our own hidden return slot

	TypeCategory returnType() const { return return_type_index.category(); }
	bool usesReturnSlot() const { return use_return_slot; }
	bool hasNormalReturn() const { return true; }
	bool mayThrow() const {
		return (control_flow_flags & static_cast<uint8_t>(IrCallFlowFlags::NoThrow)) == 0;
	}
	void applyFunctionSignatureControlFlow(const FunctionSignature& signature) {
		if (signature.is_noexcept) {
			control_flow_flags |= IrCallFlowFlags::NoThrow;
		}
	}
};

// Catch block begin marker
struct CatchBeginOp {
	TempVar exception_temp;		// Temporary holding the exception object
	TypeIndex type_index;		  // Type index for user-defined types
	TypeId canonical_type{};
	SizeInBits exception_size_in_bits{};	// Size of the caught object before reference binding
	TypeCategory exceptionType() const { return type_index.category(); }
	std::string_view catch_end_label;  // Label to jump to if not matched
	std::string_view continuation_label;	 // Parent-function continuation label after catch completes
	bool is_const;				   // True if caught by const
	CVReferenceQualifier ref_qualifier = CVReferenceQualifier::None; // Catch binding reference qualifier
	bool is_catch_all;			   // True for catch(...) - catches all exceptions
	// Cleanup variables from the try block scope (ELF Phase 1: called in landing pad before dispatch)
	std::vector<std::pair<StringHandle, VariableKey>> cleanup_vars;	 // {struct_name, variable key} LIFO order

	bool is_reference() const { return ref_qualifier != CVReferenceQualifier::None; }
	bool is_rvalue_reference() const { return ref_qualifier == CVReferenceQualifier::RValueReference; }
	bool is_lvalue_reference() const { return ref_qualifier == CVReferenceQualifier::LValueReference; }
};

// Catch block end marker
struct CatchEndOp {
	std::string_view continuation_label;	 // Label to continue parent function execution after catch funclet returns
};

// One destructor invoked by an unwind cleanup action. Locals use their
// VariableKey; a hidden return-slot result uses the caller-owned slot pointer
// and its synthetic construction flag because it has no local variable.
struct CleanupAction {
	StringHandle struct_name;
	VariableKey variable_key;
	bool is_hidden_return_slot = false;
	LocalVarId construction_flag_id;
	// Subobject cleanup inside a constructor uses `this` as a pointer plus a
	// published offset, and is skipped once the owning object is fully built.
	int base_class_offset = 0;
	bool object_is_pointer = false;
	bool call_base_object_variant = false;
	LocalVarId skip_if_constructed_id{};
};

// Function-level cleanup landing pad (ELF/Linux only)
// Emitted after the function return; called by the unwinder during phase-2 exception propagation.
	// Calls each listed destructor (LIFO order), then either calls _Unwind_Resume or
	// __cxa_call_terminate depending on whether the enclosing function is noexcept.
struct FunctionCleanupLPOp {
	std::vector<CleanupAction> cleanup_actions;	 // LIFO order; hidden return-slot result last
};

// ELF-only marker: no typed catch handler matched the thrown exception.
// Emitted right before handlers_end_label in each try block that has typed catch handlers.
// In the ELF path, this generates: load elf_exc_ptr → RAX; JMP __elf_no_match_lp_<n>
// Windows path: no-op (exceptions are handled differently).
struct ElfCatchNoMatchOp {};

// Throw exception operation
struct ThrowOp {
	TypeIndex type_index;		  // Type of exception being thrown
	TypeId canonical_type{};	  // Published exception descriptor identity when carried by IR
	TypeCategory exceptionType() const { return type_index.category(); }
	size_t size_in_bytes;		  // Size of exception object in bytes
	IrValue exception_value;		 // Value to throw (TempVar, unsigned long long, double, or StringHandle)
	CVQualifier source_cv = CVQualifier::None; // Published cv of the operand, gating same-type constructor selection
	bool is_rvalue;				// True if throwing an rvalue (can be moved)
	bool value_is_materialized = false; // True if exception_value already names/carries a fully materialized object state
};

// ============================================================================
// Windows SEH (Structured Exception Handling) Operations
// ============================================================================

// SEH __except handler begin marker
struct SehExceptBeginOp {
	TempVar filter_result;		   // Temporary holding the filter expression result (for non-constant filters)
	bool is_constant_filter;		 // True if filter is a compile-time constant
	int32_t constant_filter_value; // Constant filter value (EXCEPTION_EXECUTE_HANDLER=1, EXCEPTION_CONTINUE_SEARCH=0, etc.)
	std::string_view except_end_label;  // Label to jump to after __except block
};

// SEH __finally funclet call for normal (non-exception) flow
struct SehFinallyCallOp {
	std::string_view funclet_label;	// __finally funclet entry label
	std::string_view end_label;		// Label after __finally (continue execution)
};

// SEH filter funclet end - return filter result in EAX
struct SehFilterEndOp {
	TempVar filter_result;	   // Temporary holding the filter expression result (used when !is_constant_result)
	bool is_constant_result;	 // True if the filter result is a compile-time constant
	int32_t constant_result;	 // Constant filter result value (used when is_constant_result)
};

// SEH __leave operation - jumps to end of current __try block
struct SehLeaveOp {
	std::string_view target_label;  // Label to jump to (end of __try block or __finally)
};

// SEH GetExceptionCode() / GetExceptionInformation() intrinsic result
struct SehExceptionIntrinsicOp {
	TempVar result;	// Temporary to store the result
};

// SEH SehSaveExceptionCode: save ExceptionCode from filter funclet's [rsp+8] to parent frame slot
struct SehSaveExceptionCodeOp {
	TempVar saved_var;  // Parent-frame temp var to save exception code into
};

// SEH SehGetExceptionCodeBody: read exception code from parent-frame slot in __except body
struct SehGetExceptionCodeBodyOp {
	TempVar saved_var;  // Parent-frame slot where exception code was saved during filter
	TempVar result;		// Temporary to store the loaded exception code
};

// SEH _abnormal_termination() / AbnormalTermination(): reads ECX saved in __finally funclet prologue
struct SehAbnormalTerminationOp {
	TempVar result;	// Temporary to store the result (0=normal, non-zero=exception unwind)
};

// Helper function to format conversion operations for IR output
inline std::string formatConversionOp(
	const char* op_name,
	const ConversionOp& op,
	std::span<const StringHandle> local_debug_names) {
	std::ostringstream oss;

	// Result variable
	oss << '%' << op.result.var_number << " = " << op_name << " ";

	// From type and size
	if (const TypeInfo* from_type_info = findNativeType(op.from.category())) {
		oss << from_type_info->name();
	}
	oss << op.from.size_in_bits << " ";

	// Source value
	if (const auto* temp_var = std::get_if<TempVar>(&op.from.value)) {
		oss << '%' << temp_var->var_number;
	} else if (const auto* ull_val = std::get_if<unsigned long long>(&op.from.value)) {
		oss << *ull_val;
	} else if (const auto* string_val = std::get_if<StringHandle>(&op.from.value)) {
		oss << '%' << StringTable::getStringView(*string_val);
	} else if (const auto* local_id = std::get_if<LocalVarId>(&op.from.value)) {
		oss << '%';
		appendLocalVarName(oss, *local_id, local_debug_names);
	}

	oss << " to ";

	// To type and size
	if (const TypeInfo* to_type_info = findNativeType(op.to_type_index.category())) {
		oss << to_type_info->name();
	}
	oss << op.to_size;

	return oss.str();
}

// Helper function to format binary operations for IR output
inline std::string formatBinaryOp(
	const char* op_name,
	const BinaryOp& op,
	std::span<const StringHandle> local_debug_names) {
	std::ostringstream oss;

	// Result variable (now an IrValue that could be TempVar or string_view)
	oss << '%';
	if (const auto* temp_var = std::get_if<TempVar>(&op.result)) {
		oss << temp_var->var_number;
	} else if (const auto* string_ptr = std::get_if<StringHandle>(&op.result)) {
		oss << StringTable::getStringView(*string_ptr);
	} else if (const auto* local_id = std::get_if<LocalVarId>(&op.result)) {
		appendLocalVarName(oss, *local_id, local_debug_names);
	}
	oss << " = " << op_name << " ";

	// Type and size (from LHS, but both sides should be same after type promotion)
	if (const TypeInfo* type_info = findNativeType(op.lhs.category())) {
		oss << type_info->name();
	}
	oss << op.lhs.size_in_bits << " ";

	// LHS value
	if (const auto* ull_val_ptr = std::get_if<unsigned long long>(&op.lhs.value)) {
		oss << *ull_val_ptr;
	} else if (const auto* d_val = std::get_if<double>(&op.lhs.value)) {
		oss << *d_val;
	} else if (const auto* temp_var_ptr = std::get_if<TempVar>(&op.lhs.value)) {
		oss << '%' << temp_var_ptr->var_number;
	} else if (const auto* string_val = std::get_if<StringHandle>(&op.lhs.value)) {
		oss << '%' << StringTable::getStringView(*string_val);
	} else if (const auto* local_id = std::get_if<LocalVarId>(&op.lhs.value)) {
		oss << '%';
		appendLocalVarName(oss, *local_id, local_debug_names);
	}

	oss << ", ";

	// RHS value
	if (const auto* ull_val = std::get_if<unsigned long long>(&op.rhs.value)) {
		oss << *ull_val;
	} else if (const auto* d_val = std::get_if<double>(&op.rhs.value)) {
		oss << *d_val;
	} else if (const auto* temp_var_ptr = std::get_if<TempVar>(&op.rhs.value)) {
		oss << '%' << temp_var_ptr->var_number;
	} else if (const auto* string_val = std::get_if<StringHandle>(&op.rhs.value)) {
		oss << '%' << StringTable::getStringView(*string_val);
	} else if (const auto* local_id = std::get_if<LocalVarId>(&op.rhs.value)) {
		oss << '%';
		appendLocalVarName(oss, *local_id, local_debug_names);
	}

	return oss.str();
}

// Helper functions for converting enums to strings (for IR printing)
inline std::string linkageToString(Linkage linkage) {
	switch (linkage) {
	case Linkage::None:
		return "";
	case Linkage::C:
		return "extern \"C\"";
	case Linkage::CPlusPlus:
		return "";  // Default C++ linkage
	case Linkage::DllImport:
		return "dllimport";
	case Linkage::DllExport:
		return "dllexport";
	default:
		return "";
	}
}

inline std::string cvQualifierToString(CVQualifier cv) {
	switch (cv) {
	case CVQualifier::None:
		return "";
	case CVQualifier::Const:
		return "const";
	case CVQualifier::Volatile:
		return "volatile";
	case CVQualifier::ConstVolatile:
		return "const volatile";
	default:
		return "";
	}
}

// Helper function to format call operations for IR output
// ============================================================================
// Typed IR Operand Payload - Optional typed alternative to vector operands
// ============================================================================
// Use std::any to store typed payloads (handles incomplete types)
