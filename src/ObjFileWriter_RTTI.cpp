#include "ObjFileWriter.h"
#include "Log.h"
#include "StringLiteralTokenUtils.h"
#include <optional>

// ObjFileWriter_RTTI.cpp - Out-of-line method definitions for ObjectFileWriter
// Part of ObjectFileWriter class (unity build)

namespace {
const TypeInfo* findRttiClassTypeInfo(std::string_view class_name, TypeIndex type_index) {
	if (type_index.is_valid()) {
		const TypeInfo* type_info = tryGetTypeInfo(type_index);
		if (type_info != nullptr && type_info->getStructInfo() != nullptr) {
			return type_info;
		}
	}
	if (class_name.empty()) {
		return nullptr;
	}
	const TypeInfo* type_info = findTypeByName(StringTable::getOrInternStringHandle(class_name));
	return type_info != nullptr && type_info->getStructInfo() != nullptr ? type_info : nullptr;
}

TypeId canonicalTypeIdForRttiClass(const TypeInfo& type_info) {
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, type_info);
	if (imported.status != CanonicalTypeImportStatus::Supported || !isCanonicalClassTypeKind(table.node(imported.type).kind)) {
		throw InternalError("MSVC RTTI: class has no published canonical TypeId");
	}
	transaction.commit();
	return imported.type;
}

// Defined after MsvcTypeDescriptorMangler so every class descriptor, including
// the one published by a vtable, uses the canonical type encoder.
std::string canonicalMsvcTypeNameForRttiClass(const TypeInfo& type_info);

std::string buildMsvcTypeDescriptorSymbol(std::string_view mangled_type_name) {
	std::string_view type_desc_symbol_sv = StringBuilder()
											   .append("??_R0"sv)
											   .append(mangled_type_name.substr(1))
											   .append("@8"sv)
											   .commit();
	return std::string(type_desc_symbol_sv);
}

uint32_t getMsvcClassHierarchyAttributes(const StructTypeInfo& struct_info) {
	uint32_t attributes = 0;
	const size_t direct_base_count = struct_info.base_classes.size();
	if (direct_base_count > 1) {
		attributes |= 0x1; // CHD_MULTINH
	}

	auto hasVirtualBase = [&](const auto& self, const StructTypeInfo* current_struct) -> bool {
		if (!current_struct) {
			return false;
		}
		if (!current_struct->virtual_bases.empty()) {
			return true;
		}
		for (const auto& base : current_struct->base_classes) {
			if (base.is_virtual) {
				return true;
			}
			const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index);
			if (self(self, base_type_info ? base_type_info->getStructInfo() : nullptr)) {
				return true;
			}
		}
		return false;
	};
	if (hasVirtualBase(hasVirtualBase, &struct_info)) {
		attributes |= 0x2; // CHD_VIRTINH
	}

	return attributes;
}

} // namespace

// Map a built-in/arithmetic TypeCategory to its MSVC RTTI Type Descriptor
// code (the bit that appears between ".?A"-less prefix and the "@" terminator
// and is also embedded in the ??_R0 symbol name). Returns an empty view for
// categories that don't correspond to a standard MSVC built-in mangling.
std::string_view ObjectFileWriter::msvcBuiltinTypeCode(TypeCategory cat) {
	using namespace std::literals;
	switch (cat) {
	case TypeCategory::Void:              return "X"sv;
	case TypeCategory::Bool:              return "_N"sv;
	case TypeCategory::Char:              return "D"sv;
	case TypeCategory::UnsignedChar:      return "E"sv;
	case TypeCategory::WChar:             return "_W"sv;
	case TypeCategory::Char8:             return "_Q"sv; // C++20 char8_t
	case TypeCategory::Char16:            return "_S"sv;
	case TypeCategory::Char32:            return "_U"sv;
	case TypeCategory::Short:             return "F"sv;
	case TypeCategory::UnsignedShort:     return "G"sv;
	case TypeCategory::Int:               return "H"sv;
	case TypeCategory::UnsignedInt:       return "I"sv;
	case TypeCategory::Long:              return "J"sv;
	case TypeCategory::UnsignedLong:      return "K"sv;
	case TypeCategory::LongLong:          return "_J"sv;
	case TypeCategory::UnsignedLongLong:  return "_K"sv;
	case TypeCategory::Float:             return "M"sv;
	case TypeCategory::Double:            return "N"sv;
	case TypeCategory::LongDouble:        return "O"sv;
	case TypeCategory::Nullptr:           return "$$T"sv;
	default:                              return {};
	}
}

void ObjectFileWriter::add_function_exception_info(std::string_view mangled_name, uint32_t function_start, uint32_t function_size,
	std::span<const TryBlockInfo> try_blocks, std::span<const UnwindMapEntryInfo> unwind_map, std::span<const SehTryBlockInfo> seh_try_blocks,
	uint32_t stack_frame_size, uint8_t prologue_prefix_size, bool realigns_rbp, const CleanupFuncletPrologue& cleanup_prologue, int32_t function_cleanup_state) {
	// Check if exception info has already been added for this function
	for (const auto& existing : added_exception_functions_) {
		if (existing == mangled_name) {
			if (g_enable_debug_output)
				std::cerr << "Exception info already added for function: " << mangled_name << " - skipping" << std::endl;
			return;
		}
	}

	if (g_enable_debug_output)
		std::cerr << "Adding exception info for function: " << mangled_name << " at offset " << function_start << " size " << function_size << std::endl;
	added_exception_functions_.push_back(std::string(mangled_name));

	// Get current XDATA section size to calculate the offset for this function's unwind info
	COFFI::section* xdata_section = unwindXdataSection();
	uint32_t xdata_offset = static_cast<uint32_t>(xdata_section->get_data_size());

	// Determine if this is SEH or C++ exception handling
	bool is_seh = !seh_try_blocks.empty();
	bool is_cpp = !try_blocks.empty() || !unwind_map.empty();
	bool has_cpp_dispatch = !try_blocks.empty();
	uint32_t cpp_funcinfo_local_offset = 0;

	if (is_seh && is_cpp) {
		FLASH_LOG(Codegen, Warning, "Function has both SEH and C++ exception handling - using SEH");
		is_cpp = false;	// Prevent C++ EH metadata from corrupting SEH scope table
	}

	// Determine flags based on exception type
	uint8_t unwind_flags = 0x00;
	if (is_seh) {
			// SEH uses the handler during both dispatch and unwind.
		unwind_flags = 0x03;	 // UNW_FLAG_EHANDLER | UNW_FLAG_UHANDLER
	} else if (is_cpp) {
			// MSVC uses UHANDLER-only for C++ functions that only need cleanup/unwind
			// actions, and EHANDLER|UHANDLER when the function has actual try/catch
			// dispatch metadata.
		unwind_flags = has_cpp_dispatch ? 0x03 : 0x02;
	}

	// Build unwind codes
	UnwindCodeResult unwind_info = build_unwind_codes(is_cpp, realigns_rbp, stack_frame_size, prologue_prefix_size);
	uint32_t effective_frame_size = unwind_info.effective_frame_size;

	// Build UNWIND_INFO header + codes
	std::vector<char> xdata = {
		static_cast<char>(0x01 | (unwind_flags << 3)),  // Version 1, Flags
		static_cast<char>(unwind_info.prolog_size),		// Size of prolog
		static_cast<char>(unwind_info.count_of_codes),  // Count of unwind codes
		static_cast<char>(unwind_info.frame_reg_and_offset) // Frame register and offset
	};
	for (auto b : unwind_info.codes) {
		xdata.push_back(static_cast<char>(b));
	}

	// Add exception handler RVA placeholder when EHANDLER/UHANDLER flags are present
	uint32_t handler_rva_offset = 0;
	if (is_seh || is_cpp) {
		handler_rva_offset = static_cast<uint32_t>(xdata.size());
		appendLE_xdata(xdata, uint32_t(0));
	}

	// For C++ EH, reserve space for FuncInfo RVA pointer
	uint32_t cpp_funcinfo_rva_field_offset = 0;
	bool has_cpp_funcinfo_rva_field = false;
	if (is_cpp) {
		cpp_funcinfo_rva_field_offset = static_cast<uint32_t>(xdata.size());
		appendLE_xdata(xdata, uint32_t(0));
		has_cpp_funcinfo_rva_field = true;
	}

	// Relocation tracking
	std::vector<ScopeTableReloc> scope_relocs;
	std::vector<uint32_t> cpp_xdata_rva_field_offsets;
	std::vector<uint32_t> cpp_text_rva_field_offsets;

	// Build SEH scope table
	if (is_seh) {
		build_seh_scope_table(xdata, function_start, seh_try_blocks, scope_relocs);
	}

	// Build C++ FuncInfo and associated metadata
	if (is_cpp) {
		build_cpp_exception_metadata(xdata, xdata_offset, function_start, function_size, mangled_name, try_blocks, unwind_map, function_cleanup_state,
			effective_frame_size, stack_frame_size, cpp_funcinfo_rva_field_offset, has_cpp_funcinfo_rva_field, cpp_funcinfo_local_offset,
			cpp_xdata_rva_field_offsets, cpp_text_rva_field_offsets);
	}

	// Add the XDATA to the section
	add_data(xdata, SectionType::XDATA);
	recordFunctionXdataRange(mangled_name, xdata_offset, static_cast<uint32_t>(xdata.size()));

	// Emit relocations for exception handler and metadata
	emit_exception_relocations(xdata_offset, handler_rva_offset, is_seh, is_cpp,
							   scope_relocs, cpp_xdata_rva_field_offsets, cpp_text_rva_field_offsets);

	// Build and emit PDATA entries
	build_pdata_entries(function_start, function_size, mangled_name, try_blocks, unwind_map, is_cpp, xdata_offset, unwind_info,
		cpp_funcinfo_local_offset, cleanup_prologue);
}

void ObjectFileWriter::finalize_debug_info() {
	if (g_enable_debug_output)
		std::cerr << "finalize_debug_info: Generating debug information..." << std::endl;
	// Exception info is now handled directly in IRConverter finalization logic

	// Finalize the current function before generating debug sections
	debug_builder_.finalizeCurrentFunction();

	// Set the correct text section number for symbol references
	uint16_t text_section_number = static_cast<uint16_t>(sectiontype_to_index[SectionType::TEXT] + 1);
	debug_builder_.setTextSectionNumber(text_section_number);
	if (g_enable_debug_output)
		std::cerr << "DEBUG: Set text section number to " << text_section_number << "\n";

	// Generate debug sections
	auto debug_s_data = debug_builder_.generateDebugS();
	auto debug_t_data = debug_builder_.generateDebugT();

	// Add debug relocations
	const auto& debug_relocations = debug_builder_.getDebugRelocations();
	for (const auto& reloc : debug_relocations) {
		add_debug_relocation(reloc.offset, reloc.symbol_name, reloc.relocation_type);
	}
	if (g_enable_debug_output)
		std::cerr << "DEBUG: Added " << debug_relocations.size() << " debug relocations\n";

	// Add debug data to sections
	if (!debug_s_data.empty()) {
		add_data(std::vector<char>(debug_s_data.begin(), debug_s_data.end()), SectionType::DEBUG_S);
		if (g_enable_debug_output)
			std::cerr << "Added " << debug_s_data.size() << " bytes of .debug$S data" << std::endl;
	}
	if (!debug_t_data.empty()) {
		add_data(std::vector<char>(debug_t_data.begin(), debug_t_data.end()), SectionType::DEBUG_T);
		if (g_enable_debug_output)
			std::cerr << "Added " << debug_t_data.size() << " bytes of .debug$T data" << std::endl;
	}
}

// Add a string literal to the .rdata section and return its symbol name
std::string_view ObjectFileWriter::add_string_literal(std::string_view str_content) {
	// Generate a unique symbol name for this string literal
	std::string_view symbol_name = StringBuilder().append(".str."sv).append(string_literal_counter_++).commit();

	// Get current offset in .rdata section
	auto rdata_section = coffi_.get_sections()[sectiontype_to_index[SectionType::RDATA]];
	uint32_t offset = rdata_section->get_data_size();

	// Process the string: remove quotes and handle escape sequences
	// Reuse buffer and clear it (capacity is retained)
	string_literal_buffer_.clear();
	string_literal_buffer_.reserve(str_content.size() + 1);

	const auto parsed_literal = FlashCpp::parseStringLiteralToken(str_content);
	if (parsed_literal.is_raw) {
		if (parsed_literal.has_delimited_content) {
			string_literal_buffer_.append(parsed_literal.content);
		} else {
			string_literal_buffer_.append(parsed_literal.normalized_token);
		}
	} else if (parsed_literal.has_delimited_content) {
		// Remove quotes
		std::string_view content = parsed_literal.content;

		// Process escape sequences
		for (size_t i = 0; i < content.size(); ++i) {
			if (content[i] == '\\' && i + 1 < content.size()) {
				switch (content[i + 1]) {
				case 'n':
					string_literal_buffer_ += '\n';
					++i;
					break;
				case 't':
					string_literal_buffer_ += '\t';
					++i;
					break;
				case 'r':
					string_literal_buffer_ += '\r';
					++i;
					break;
				case '\\':
					string_literal_buffer_ += '\\';
					++i;
					break;
				case '"':
					string_literal_buffer_ += '"';
					++i;
					break;
				case '0':
					string_literal_buffer_ += '\0';
					++i;
					break;
				default:
					string_literal_buffer_ += content[i];
					break;
				}
			} else {
				string_literal_buffer_ += content[i];
			}
		}
	} else {
		// Copy the raw string content
		string_literal_buffer_.append(str_content);
	}

	// Add null terminator
	string_literal_buffer_ += '\0';

	// Add the string data to .rdata section (span constructed from string)
	add_data(std::span(string_literal_buffer_), SectionType::RDATA);

	// Add a symbol for this string literal
	auto symbol = coffi_.add_symbol(symbol_name);
	symbol->set_type(IMAGE_SYM_TYPE_NOT_FUNCTION);
	symbol->set_storage_class(IMAGE_SYM_CLASS_STATIC);
	symbol->set_section_number(rdata_section->get_index() + 1);
	symbol->set_value(offset);

	if (g_enable_debug_output)
		std::cerr << "Added string literal '" << string_literal_buffer_.substr(0, string_literal_buffer_.size() - 1)
				  << "' at offset " << offset << " with symbol " << symbol_name << std::endl;

	return symbol_name;
}

// Add a global variable with raw initialization data
void ObjectFileWriter::add_global_variable_data(std::string_view var_name, size_t size_in_bytes,
												bool is_initialized, std::span<const char> init_data, bool is_rodata,
												bool is_selectany, bool has_absolute_relocation) {
	(void)has_absolute_relocation; // COFF permits absolute pointer relocations in .rdata.
	if (is_selectany) {
		// MSVC __declspec(selectany): each definition lives in its own COMDAT section
		// (e.g. .data$_Avx2WmemEnabledWeakValue) with IMAGE_COMDAT_SELECT_ANY so the
		// linker may pick any duplicate from this TU or from the CRT.
		const char* section_prefix = is_rodata ? ".rdata$" : (is_initialized ? ".data$" : ".bss$");
		std::string section_name = std::string(section_prefix) + std::string(var_name);
		int32_t flags = IMAGE_SCN_LNK_COMDAT | IMAGE_SCN_ALIGN_4BYTES;
		if (is_rodata) {
			flags |= IMAGE_SCN_MEM_READ | IMAGE_SCN_CNT_INITIALIZED_DATA;
		} else if (is_initialized) {
			flags |= IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE | IMAGE_SCN_CNT_INITIALIZED_DATA;
		} else {
			flags |= IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE | IMAGE_SCN_CNT_UNINITIALIZED_DATA;
		}

		COFFI::section* section = coffi_.add_section(section_name);
		section->set_flags(flags);

		if ((is_initialized || is_rodata) && !init_data.empty()) {
			section->append_data(init_data.data(), init_data.size());
		} else {
			std::vector<char> zero_data(size_in_bytes, 0);
			section->append_data(zero_data.data(), zero_data.size());
		}

		auto section_sym = coffi_.add_symbol(section_name);
		section_sym->set_type(IMAGE_SYM_TYPE_NOT_FUNCTION);
		section_sym->set_storage_class(IMAGE_SYM_CLASS_STATIC);
		section_sym->set_section_number(section->get_index() + 1);
		section_sym->set_value(0);

		COFFI::auxiliary_symbol_record_5 aux = {};
		aux.length = static_cast<uint32_t>(size_in_bytes);
		aux.number_of_relocations = 0;
		aux.number_of_linenumbers = 0;
		aux.check_sum = 0;
		aux.number = 0;
		aux.selection = IMAGE_COMDAT_SELECT_ANY;
		COFFI::auxiliary_symbol_record aux_record;
		std::memcpy(aux_record.value, &aux, sizeof(aux_record.value));
		section_sym->get_auxiliary_symbols().push_back(aux_record);
		section_sym->set_aux_symbols_number(1);

		defineComdatExternalSymbol(section, var_name, 0, false, true);

		if (g_enable_debug_output)
			std::cerr << "Added selectany COMDAT global '" << var_name << "' in section '"
					  << section_name << "' (size: " << size_in_bytes << " bytes)" << std::endl;
		return;
	}

	SectionType section_type = is_rodata ? SectionType::RDATA : (is_initialized ? SectionType::DATA : SectionType::BSS);
	auto section = coffi_.get_sections()[sectiontype_to_index[section_type]];
	uint32_t offset = static_cast<uint32_t>(section->get_data_size());

	if (g_enable_debug_output)
		std::cerr << "DEBUG: add_global_variable_data - var_name=" << var_name
				  << " size=" << size_in_bytes << " is_initialized=" << is_initialized << " is_rodata=" << is_rodata << "\n";

	if ((is_initialized || is_rodata) && !init_data.empty()) {
		// Add initialized data to .data or .rdata section
		add_data(init_data, section_type);
	} else {
		// For .bss or uninitialized, use zero-filled data
		std::vector<char> zero_data(size_in_bytes, 0);
		add_data(zero_data, (is_initialized || is_rodata) ? section_type : SectionType::BSS);
	}

	// Promote an existing UNDEF created by an earlier text reloc in a native
	// COMDAT. Relocs already point at that index; adding a second symbol would
	// leave those relocs bound to an unresolved external.
	auto* symbol = coffi_.get_symbol(var_name);
	if (symbol != nullptr && symbol->get_section_number() > 0) {
		throw InternalError("Global variable already defined");
	}
	if (symbol == nullptr) {
		symbol = coffi_.add_symbol(var_name);
	}
	symbol->set_type(IMAGE_SYM_TYPE_NOT_FUNCTION);
	symbol->set_storage_class(IMAGE_SYM_CLASS_EXTERNAL);	 // Global variables are external
	symbol->set_section_number(section->get_index() + 1);
	symbol->set_value(offset);
	symbol_index_cache_[std::string(var_name)] = symbol->get_index();

	if (g_enable_debug_output)
		std::cerr << "Added global variable '" << var_name << "' at offset " << offset
				  << " in " << (is_rodata ? ".rdata" : (is_initialized ? ".data" : ".bss")) << " section (size: " << size_in_bytes << " bytes)" << std::endl;
}

// Add a vtable to .rdata section with RTTI support
// vtable_symbol: mangled vtable symbol name (e.g., "??_7Base@@6B@")
// function_symbols: span of mangled function names in vtable order
// class_name: name of the class for RTTI
// base_class_names: span of base class names for RTTI (legacy)
// base_class_info: detailed base class information for proper RTTI
void ObjectFileWriter::add_vtable(std::string_view vtable_symbol, std::span<const std::string_view> function_symbols,
								  std::string_view class_name, std::span<const std::string_view> base_class_names,
								  std::span<const BaseClassDescriptorInfo> base_class_info,
								  std::span<const int64_t> virtual_base_offsets,
								  [[maybe_unused]] const RTTITypeInfo* rtti_info,
								  [[maybe_unused]] TypeIndex subobject_type_index,
								  [[maybe_unused]] int64_t offset_to_top) {
	const bool is_secondary_vtable = offset_to_top != 0;

	if (g_enable_debug_output)
		std::cerr << "DEBUG: add_vtable - vtable_symbol=" << vtable_symbol
				  << " class=" << class_name
				  << " with " << function_symbols.size() << " entries"
				  << " and " << base_class_names.size() << " base classes" << std::endl;

	// Each MSVC RTTI component is its own SELECT_ANY COMDAT. Extra EXTERNAL
	// leaders in one SELECT_ANY section become LNK2005 strong defs.
	//   ??_R0 - Type Descriptor
	//   ??_R1 - Base Class Descriptor(s)
	//   ??_R2 - Base Class Array
	//   ??_R3 - Class Hierarchy Descriptor
	//   ??_R4 - Complete Object Locator
	// The vtable always describes the complete object, including a secondary
	// vtable for a base subobject, so the descriptor identity comes from the
	// class name. The legacy subobject TypeIndex only selects vbase offsets.
	const TypeInfo* class_type_info = findRttiClassTypeInfo(class_name, {});
	if (class_type_info == nullptr) {
		throw InternalError("MSVC RTTI: vtable class has no published TypeInfo");
	}
	// Every RTTI component uses the canonical name, the same one that
	// compile-time typeid(Class) publishes through its canonical TypeId.
	const std::string mangled_class_name = canonicalMsvcTypeNameForRttiClass(*class_type_info);
	// ??_R0 - Type Descriptor (16 bytes header + mangled name)
	const std::string type_desc_symbol = emitMsvcTypeDescriptor(mangled_class_name);
	const std::string chd_symbol = "??_R3" + mangled_class_name + "8";

	if (!is_secondary_vtable) {
		std::vector<std::string> bcd_symbol_names;

		// ??_R1 - Base Class Descriptors (one for self + one per base)
		// Self descriptor
		std::string self_bcd_symbol = "??_R1" + mangled_class_name + "8";  // "8" suffix for self
		std::vector<char> self_bcd_data;
		self_bcd_data.reserve(28);  // 7 image-relative / scalar DWORDs
		// type_descriptor image-relative pointer (4 bytes) - relocation at +0
		ObjectFileCommon::appendZeros(self_bcd_data, 4);
		// num_contained_bases (4 bytes)
		ObjectFileCommon::appendLE(self_bcd_data, static_cast<uint32_t>(base_class_info.size()));
		// mdisp (4 bytes) - 0 for self
		ObjectFileCommon::appendLE(self_bcd_data, uint32_t(0));
		// pdisp (4 bytes) - -1 for non-virtual
		ObjectFileCommon::appendLE(self_bcd_data, uint32_t(0xFFFFFFFF));
		// vdisp (4 bytes) - 0
		ObjectFileCommon::appendLE(self_bcd_data, uint32_t(0));
		// attributes (4 bytes) - include the pClassDescriptor field
		ObjectFileCommon::appendLE(self_bcd_data, uint32_t(0x40));
		// class hierarchy descriptor image-relative pointer (4 bytes) - relocation at +24
		ObjectFileCommon::appendZeros(self_bcd_data, 4);
		std::vector<NamedComdatReloc> self_bcd_relocs{
			{0, type_desc_symbol, IMAGE_REL_AMD64_ADDR32NB},
			{24, chd_symbol, IMAGE_REL_AMD64_ADDR32NB}};
		emitVagueLinkageComdatRdataNamed(self_bcd_symbol, self_bcd_data, self_bcd_relocs, 0);
		bcd_symbol_names.push_back(self_bcd_symbol);

		// Base class descriptors
		for (size_t i = 0; i < base_class_info.size(); ++i) {
			const auto& bci = base_class_info[i];
			const TypeInfo* base_type_info = findRttiClassTypeInfo(bci.name, {});
			if (base_type_info == nullptr) {
				throw InternalError("MSVC RTTI: base class has no published TypeInfo");
			}
			const std::string base_mangled = canonicalMsvcTypeNameForRttiClass(*base_type_info);
			const std::string base_type_desc_symbol = emitMsvcTypeDescriptor(base_mangled);
			std::string_view base_bcd_symbol_sv = StringBuilder()
													  .append("??_R1"sv)
													  .append(mangled_class_name)
													  .append("0"sv)
													  .append(base_mangled)
													  .append("_"sv)
													  .append(static_cast<uint64_t>(bcd_symbol_names.size()))
													  .commit();
			std::string base_bcd_symbol(base_bcd_symbol_sv);
			std::vector<char> base_bcd_data;
			// type_descriptor image-relative pointer (4 bytes)
			ObjectFileCommon::appendZeros(base_bcd_data, 4);
			// num_contained_bases (4 bytes) - actual value from base class info
			ObjectFileCommon::appendLE(base_bcd_data, bci.num_contained_bases);
			// mdisp (4 bytes) - offset of base in derived class
			ObjectFileCommon::appendLE(base_bcd_data, bci.offset);
			// pdisp (4 bytes) - vbtable displacement
			// -1 for non-virtual bases (not applicable)
			// 0+ for virtual bases (offset into vbtable)
			ObjectFileCommon::appendLE(base_bcd_data, bci.is_virtual ? 0 : -1);
			// vdisp (4 bytes) - displacement inside vbtable (0 for simplicity)
			ObjectFileCommon::appendLE(base_bcd_data, uint32_t(0));
			// attributes (4 bytes) - flags
			// Bit 0: virtual base (1 if virtual, 0 if non-virtual)
			// Bit 6: pClassDescriptor field is present
			ObjectFileCommon::appendLE(base_bcd_data, (bci.is_virtual ? 1u : 0u) | 0x40u);
			// class hierarchy descriptor image-relative pointer (4 bytes)
			ObjectFileCommon::appendZeros(base_bcd_data, 4);
			std::vector<NamedComdatReloc> base_bcd_relocs{
				{0, base_type_desc_symbol, IMAGE_REL_AMD64_ADDR32NB},
				{24, chd_symbol, IMAGE_REL_AMD64_ADDR32NB}};
			emitVagueLinkageComdatRdataNamed(base_bcd_symbol, base_bcd_data, base_bcd_relocs, 0);
			bcd_symbol_names.push_back(std::move(base_bcd_symbol));
		}

		// ??_R2 - Base Class Array (pointers to all BCDs)
		std::string bca_symbol = "??_R2" + mangled_class_name + "8";
		std::vector<char> bca_data(bcd_symbol_names.size() * 4, 0);
		std::vector<NamedComdatReloc> bca_relocs;
		bca_relocs.reserve(bcd_symbol_names.size());
		for (size_t i = 0; i < bcd_symbol_names.size(); ++i) {
			bca_relocs.push_back({static_cast<uint32_t>(i * 4), bcd_symbol_names[i], IMAGE_REL_AMD64_ADDR32NB});
		}
		emitVagueLinkageComdatRdataNamed(bca_symbol, bca_data, bca_relocs, 0);

		// ??_R3 - Class Hierarchy Descriptor
		std::vector<char> chd_data;
		// signature (4 bytes) - 0
		ObjectFileCommon::appendLE(chd_data, uint32_t(0));
		// attributes (4 bytes) - inheritance model flags
		ObjectFileCommon::appendLE(chd_data, getMsvcClassHierarchyAttributes(*class_type_info->getStructInfo()));
		// num_base_classes (4 bytes) - total including self
		ObjectFileCommon::appendLE(chd_data, static_cast<uint32_t>(bcd_symbol_names.size()));
		// base_class_array image-relative pointer (4 bytes)
		ObjectFileCommon::appendZeros(chd_data, 4);
		std::vector<NamedComdatReloc> chd_relocs{{12, bca_symbol, IMAGE_REL_AMD64_ADDR32NB}};
		emitVagueLinkageComdatRdataNamed(chd_symbol, chd_data, chd_relocs, 0);
	}

	// ??_R4 - Complete Object Locator
	std::string col_symbol = is_secondary_vtable
		? (std::string(vtable_symbol) + "$col")
		: ("??_R4" + mangled_class_name + "6B@");
	std::vector<char> col_data;
	// signature (4 bytes) - 1 for 64-bit
	ObjectFileCommon::appendLE(col_data, uint32_t(1));
	// offset (4 bytes) - offset of this vtable within the complete object
	ObjectFileCommon::appendLE(col_data, static_cast<uint32_t>(-offset_to_top));
	// cd_offset (4 bytes) - 0
	ObjectFileCommon::appendLE(col_data, uint32_t(0));
	// type_descriptor image-relative pointer (4 bytes) - relocation at +12
	ObjectFileCommon::appendZeros(col_data, 4);
	// hierarchy image-relative pointer (4 bytes) - relocation at +16
	ObjectFileCommon::appendZeros(col_data, 4);
	// self image-relative pointer (4 bytes) - relocation at +20
	ObjectFileCommon::appendZeros(col_data, 4);
	std::vector<NamedComdatReloc> col_relocs{
		{12, type_desc_symbol, IMAGE_REL_AMD64_ADDR32NB},
		{16, chd_symbol, IMAGE_REL_AMD64_ADDR32NB},
		{20, col_symbol, IMAGE_REL_AMD64_ADDR32NB}};
	emitVagueLinkageComdatRdataNamed(col_symbol, col_data, col_relocs, 0);

	// Layout: [vbase offsets in reverse order][COL pointer][function pointers...]
	// The vptr points at the first function. Keeping the entries in reverse
	// order makes virtual-base index zero the closest entry, matching the
	// Itanium prefix convention and the backend's vtable[-(2+i)] lookup.
	size_t vtable_size = (virtual_base_offsets.size() + 1 + function_symbols.size()) * 8;
	std::vector<char> vtable_data(vtable_size, 0);
	for (size_t i = 0; i < virtual_base_offsets.size(); ++i) {
		const int64_t offset = virtual_base_offsets[virtual_base_offsets.size() - 1 - i];
		std::memcpy(vtable_data.data() + i * sizeof(int64_t), &offset, sizeof(offset));
	}
	// COL (Complete Object Locator) pointer at vtable[0] (before actual vtable)
	uint32_t col_reloc_offset = static_cast<uint32_t>(virtual_base_offsets.size() * 8);
	// Vtable symbol points to the first virtual function, AFTER COL
	uint32_t vtable_symbol_offset = static_cast<uint32_t>((virtual_base_offsets.size() + 1) * 8);
	std::vector<NamedComdatReloc> vtable_relocs;
	vtable_relocs.push_back({col_reloc_offset, col_symbol, IMAGE_REL_AMD64_ADDR64});
	for (size_t i = 0; i < function_symbols.size(); ++i) {
		if (function_symbols[i].empty()) {
			// Skip empty entries (pure virtual functions might be empty initially)
			continue;
		}
		vtable_relocs.push_back({
			vtable_symbol_offset + static_cast<uint32_t>(i * 8),
			std::string(function_symbols[i]),
			IMAGE_REL_AMD64_ADDR64});
	}
	emitVagueLinkageComdatRdataNamed(vtable_symbol, vtable_data, vtable_relocs, vtable_symbol_offset);
}

// Get or create MSVC _ThrowInfo metadata for a built-in thrown type.
// Layout mirrors MSVC x64 objects; the type code comes from msvcBuiltinTypeCode
// (H=int, N=double, _N=bool, ...):
//   _TI1<code>            ThrowInfo (0x1C bytes)
//   _CTA1<code>           CatchableTypeArray (0x0C bytes)
//   _CT??_R0<code>@84     CatchableType (0x24 bytes)
//   ??_R0<code>@8         RTTI Type Descriptor
std::string ObjectFileWriter::get_or_create_builtin_throwinfo(TypeCategory type) {
	std::string_view code = msvcBuiltinTypeCode(type);
	if (code.empty() || type == TypeCategory::Void) {
		return std::string();
	}

	std::string throw_info_symbol(StringBuilder().append("_TI1"sv).append(code).commit());
	auto* existing_throw_info = coffi_.get_symbol(throw_info_symbol);
	if (existing_throw_info && existing_throw_info->get_section_number() > 0) {
		return throw_info_symbol;
	}

	// Delegate to the shared emitMsvcTypeDescriptor path so that
	// symbol_index_cache_ is populated — avoids duplicate symbols when
	// both throw(T) and typeid(T) appear in the same TU.
	const std::string type_desc_symbol_name = get_or_create_builtin_type_descriptor(type);

	// Emit CatchableType: _CT??_R0<code>@84 (0x24 bytes)
	std::string catchable_type_symbol_name(StringBuilder().append("_CT??_R0"sv).append(code).append("@84"sv).commit());
	auto* existing_catchable_type = coffi_.get_symbol(catchable_type_symbol_name);
	if (existing_catchable_type == nullptr || existing_catchable_type->get_section_number() <= 0) {
		std::vector<char> ct_data(0x24, 0);
		// properties = 1 (simple by-value scalar)
		ct_data[0] = 0x01;
		// thisDisplacement.pdisp = -1
		ct_data[0x0C] = static_cast<char>(0xFF);
		ct_data[0x0D] = static_cast<char>(0xFF);
		ct_data[0x0E] = static_cast<char>(0xFF);
		ct_data[0x0F] = static_cast<char>(0xFF);
		const uint32_t type_size = static_cast<uint32_t>(get_type_size_bits(type) / 8);
		// sizeOrOffset
		ct_data[0x14] = static_cast<char>(type_size & 0xFF);
		ct_data[0x15] = static_cast<char>((type_size >> 8) & 0xFF);
		ct_data[0x16] = static_cast<char>((type_size >> 16) & 0xFF);
		ct_data[0x17] = static_cast<char>((type_size >> 24) & 0xFF);
		// pType -> ??_R0<code>@8 (image-relative)
		std::vector<NamedComdatReloc> ct_relocs{{0x04, type_desc_symbol_name, IMAGE_REL_AMD64_ADDR32NB}};
		emitVagueLinkageComdatRdataNamed(catchable_type_symbol_name, ct_data, ct_relocs, 0);
	}

	// Emit CatchableTypeArray: _CTA1<code> (0x0C bytes)
	std::string cta_symbol_name(StringBuilder().append("_CTA1"sv).append(code).commit());
	auto* existing_cta = coffi_.get_symbol(cta_symbol_name);
	if (existing_cta == nullptr || existing_cta->get_section_number() <= 0) {
		std::vector<char> cta_data(0x0C, 0);
		// nCatchableTypes = 1
		cta_data[0] = 0x01;
		std::vector<NamedComdatReloc> cta_relocs{{0x04, catchable_type_symbol_name, IMAGE_REL_AMD64_ADDR32NB}};
		emitVagueLinkageComdatRdataNamed(cta_symbol_name, cta_data, cta_relocs, 0);
	}

	// Emit ThrowInfo: _TI1<code> (0x1C bytes), with pCatchableTypeArray at +0x0C
	std::vector<char> ti_data(0x1C, 0);
	std::vector<NamedComdatReloc> ti_relocs{{0x0C, cta_symbol_name, IMAGE_REL_AMD64_ADDR32NB}};
	emitVagueLinkageComdatRdataNamed(throw_info_symbol, ti_data, ti_relocs, 0);

	if (g_enable_debug_output)
		std::cerr << "Created builtin throw metadata symbol: " << throw_info_symbol << std::endl;
	return throw_info_symbol;
}

namespace {
// Canonical types can contain arbitrarily nested pointers, callables, and template arguments.
// Keep their traversal on a worklist so that mangling does not consume native stack with depth.
class MsvcTypeDescriptorMangler {
public:
	explicit MsvcTypeDescriptorMangler(CanonicalTypeTable& table) : table_(table) {}

	std::string encode(TypeId type) {
		contexts_.emplace_back();
		output() += '.';
		work_.push_back({Operation::ResultType, type});
		while (!work_.empty()) {
			const Work item = work_.back();
			work_.pop_back();
			switch (item.operation) {
			case Operation::Type:
			case Operation::PointeeType:
			case Operation::ResultType:
			case Operation::EscapedType:
				appendType(item.type, item.operation);
				break;
			case Operation::MemberFunction:
				appendFunction(item.type, true);
				break;
			case Operation::Parameters:
				appendParameter(item.type);
				break;
			case Operation::FunctionEnd:
				appendFunctionEnd(item.type);
				break;
			case Operation::SaveParameter:
				if (output().size() - item.offset > 1 && contexts_.back().parameters.size() < 10) {
					contexts_.back().parameters.push_back(item.type);
				}
				break;
			case Operation::Name:
				appendName(item.type);
				break;
			case Operation::Namespace:
				appendNamespace(NamespaceHandle{static_cast<uint16_t>(item.offset)});
				break;
			case Operation::TemplateArguments:
				appendTemplateArgument(item.type);
				break;
			case Operation::TemplateNameEnd: {
				const std::string name = std::move(output());
				contexts_.pop_back();
				appendNameComponent(name);
				break;
			}
			}
		}
		return std::move(output());
	}

private:
	enum class Operation : uint8_t {
		Type, PointeeType, ResultType, EscapedType, MemberFunction, Parameters, FunctionEnd,
		SaveParameter, Name, Namespace, TemplateArguments, TemplateNameEnd,
	};
	struct Work {
		Operation operation;
		TypeId type;
		size_t offset = 0;
	};
	struct BackReferences {
		// Template arguments have their own output and back-reference tables.
		std::string output;
		std::vector<std::string> names;
		std::vector<TypeId> parameters;
	};

	std::string& output() {
		return contexts_.back().output;
	}

	static const TypeInfo& nominalTypeInfo(CanonicalTypeTable& table, TypeId type, CanonicalTypeKind kind) {
		const TypeInfo* info = nullptr;
		if (kind == CanonicalTypeKind::Enum) {
			info = tryFindTypeInfoByEntityId(table.enumEntity(type));
		} else if (kind == CanonicalTypeKind::NestedRecord) {
			info = tryFindTypeInfoByEntityId(table.nestedRecordEntity(type));
		} else {
			info = NameMangling::tryFindPublishedClassTypeInfoForCanonicalOwner(table, type);
		}
		if (info == nullptr) {
			throw InternalError("MSVC RTTI: canonical type has no published nominal name");
		}
		return *info;
	}

	void appendNameComponent(std::string_view name) {
		auto& names = contexts_.back().names;
		const auto found = std::ranges::find(names, name);
		if (found != names.end()) {
			output() += static_cast<char>('0' + (found - names.begin()));
			return;
		}
		if (names.size() < 10) {
			names.emplace_back(name);
		}
		output() += name;
		output() += '@';
	}

	void appendNamespace(NamespaceHandle ns) {
		for (; ns.isValid() && !ns.isGlobal(); ns = gNamespaceRegistry.getParent(ns)) {
			appendNameComponent(gNamespaceRegistry.getName(ns));
		}
		output() += '@';
	}

	static std::string_view unqualifiedName(std::string_view name) {
		const size_t scope = name.rfind("::");
		return name.substr(scope == std::string_view::npos ? 0 : scope + 2);
	}

	void appendName(TypeId type) {
		const CanonicalTypeKind kind = table_.node(type).kind;
		const TypeInfo& info = nominalTypeInfo(table_, type, kind);
		if (kind == CanonicalTypeKind::NestedRecord) {
			appendNameComponent(unqualifiedName(info.name().view()));
			work_.push_back({Operation::Name, table_.nestedRecordOwner(type)});
			return;
		}
		if (kind == CanonicalTypeKind::TemplateSpecialization) {
			const StringHandle primary = info.baseTemplateName();
			if (!primary.isValid()) {
				throw InternalError("MSVC RTTI: specialization has no published primary name");
			}
			const TypeId owner = table_.templateSpecializationOwner(type);
			if (owner) {
				work_.push_back({Operation::Name, owner});
			} else {
				const NamespaceHandle ns = info.sourceNamespace().isValid() ? info.sourceNamespace() : info.namespaceHandle();
				work_.push_back({Operation::Namespace, {}, ns.index});
			}
			work_.push_back({Operation::TemplateNameEnd, {}});
			const TypeId args = table_.templateSpecializationArguments(type);
			if (args) {
				work_.push_back({Operation::TemplateArguments, args});
			}
			contexts_.emplace_back();
			output() += "?$";
			appendNameComponent(unqualifiedName(primary.view()));
			return;
		}

		std::string_view name = info.name().view();
		if (name.find("::") == std::string_view::npos) {
			appendNameComponent(name);
			appendNamespace(info.namespaceHandle());
			return;
		}
		for (size_t scope = name.rfind("::"); scope != std::string_view::npos; scope = name.rfind("::")) {
			appendNameComponent(name.substr(scope + 2));
			name = name.substr(0, scope);
		}
		appendNameComponent(name);
		output() += '@';
	}

	void appendTemplateArgument(TypeId link) {
		if (const TypeId next = table_.templateArgumentNext(link)) {
			work_.push_back({Operation::TemplateArguments, next});
		}
		switch (table_.templateArgumentKind(link)) {
		case CanonicalTemplateArgKind::Type:
			work_.push_back({Operation::EscapedType, table_.templateArgumentType(link)});
			return;
		case CanonicalTemplateArgKind::Value: {
			const CanonicalTypeNode value = table_.node(table_.templateArgumentValue(link));
			if (value.kind != CanonicalTypeKind::IntegralValue) {
				break;
			}
			CanonicalTypeNode representation = table_.node(value.child);
			if (representation.kind == CanonicalTypeKind::Enum) {
				representation = table_.node(table_.enumLayout(table_.enumEntity(value.child)).underlying_type);
			}
			output() += "$0";
			if (canonicalBuiltinIsSigned(representation.builtin)) {
				NameMangling::appendMsvcNumber(output(), static_cast<int64_t>(value.array_extent));
			} else {
				NameMangling::appendMsvcUnsignedNumber(output(), value.array_extent);
			}
			return;
		}
		default:
			break;
		}
		throw InternalError("MSVC RTTI: unsupported canonical template argument");
	}

	void appendParameter(TypeId link) {
		if (const TypeId next = table_.functionParameterNext(link)) {
			work_.push_back({Operation::Parameters, next});
		}
		const TypeId parameter = table_.functionParameterType(link);
		const auto& parameters = contexts_.back().parameters;
		const auto found = std::ranges::find(parameters, parameter);
		if (found != parameters.end()) {
			output() += static_cast<char>('0' + (found - parameters.begin()));
			return;
		}
		if (parameters.size() < 10) {
			work_.push_back({Operation::SaveParameter, parameter, output().size()});
		}
		work_.push_back({Operation::Type, parameter});
	}

	void appendFunction(TypeId type, bool has_this) {
		const CanonicalTypeNode node = table_.node(type);
		if (node.kind != CanonicalTypeKind::Function ||
			hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::DependentNoexceptFunction)) {
			throw InternalError("MSVC RTTI: expected a concrete canonical function");
		}
		if (has_this) {
			NameMangling::appendMsvcThisQualifierCode(output(), functionRefQualifier(node), node.qualifiers);
		}
		static_assert(static_cast<uint8_t>(CanonicalCallingConvention::Count) == static_cast<uint8_t>(CallingConvention::Clrcall) + 1);
		NameMangling::appendMsvcCallingConventionCode(output(), static_cast<CallingConvention>(node.builtin));
		work_.push_back({Operation::FunctionEnd, type});
		if (const TypeId params = table_.functionParameters(type)) {
			work_.push_back({Operation::Parameters, params});
		}
		work_.push_back({Operation::ResultType, node.child});
	}

	static ReferenceQualifier functionRefQualifier(CanonicalTypeNode node) {
		if (hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::FunctionLValueRef)) {
			return ReferenceQualifier::LValueReference;
		}
		if (hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::FunctionRValueRef)) {
			return ReferenceQualifier::RValueReference;
		}
		return ReferenceQualifier::None;
	}

	void appendFunctionEnd(TypeId type) {
		const CanonicalTypeNode node = table_.node(type);
		if (hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::VariadicFunction)) {
			output() += 'Z';
		} else {
			output() += table_.functionParameters(type) ? '@' : 'X';
		}
		output() += hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::NoexceptFunction) ? "_E" : "Z";
	}

	void appendArray(TypeId type, Operation encoding) {
		if (encoding == Operation::PointeeType) {
			output() += 'A';
		} else if (encoding != Operation::Type) {
			output() += "$$B";
		}
		output() += 'Y';
		size_t rank = 0;
		for (CanonicalTypeNode node = table_.node(type); node.kind == CanonicalTypeKind::Array; node = table_.node(node.child)) {
			++rank;
		}
		NameMangling::appendMsvcUnsignedNumber(output(), rank);
		for (CanonicalTypeNode node = table_.node(type); node.kind == CanonicalTypeKind::Array; node = table_.node(type)) {
			const bool has_bound = hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::KnownArrayBound);
			NameMangling::appendMsvcUnsignedNumber(output(), has_bound ? node.array_extent : 0);
			type = node.child;
		}
		work_.push_back({Operation::EscapedType, type});
	}

	void appendType(TypeId type, Operation encoding) {
		CanonicalTypeNode node = table_.node(type);
		CVQualifier cv = CVQualifier::None;
		if (node.kind == CanonicalTypeKind::Qualified) {
			cv = node.qualifiers;
			type = node.child;
			node = table_.node(type);
		}
		const bool pointer = node.kind == CanonicalTypeKind::Pointer || node.kind == CanonicalTypeKind::MemberObjectPointer ||
			node.kind == CanonicalTypeKind::MemberFunctionPointer;
		const bool nominal = isCanonicalClassTypeKind(node.kind) || node.kind == CanonicalTypeKind::Enum;
		if (encoding == Operation::PointeeType && node.kind != CanonicalTypeKind::Array && node.kind != CanonicalTypeKind::Function) {
			// Pointee CV precedes the type, including the CV-bearing P/Q/R/S pointer code.
			NameMangling::appendCVQualifier(output(), cv);
		} else if (encoding == Operation::ResultType && (nominal || (!pointer && cv != CVQualifier::None)) &&
			(node.kind != CanonicalTypeKind::Builtin || node.builtin != CanonicalBuiltinKind::Void)) {
			output() += '?';
			NameMangling::appendCVQualifier(output(), cv);
		} else if (encoding == Operation::EscapedType && !pointer && cv != CVQualifier::None) {
			output() += "$$C";
			NameMangling::appendCVQualifier(output(), cv);
		}
		if (pointer) {
			output() += static_cast<char>('P' + static_cast<uint8_t>(cv));
		}

		switch (node.kind) {
		case CanonicalTypeKind::Builtin: {
			const auto category = canonicalBuiltinToTypeCategory(node.builtin);
			const std::string_view code = node.builtin == CanonicalBuiltinKind::SignedChar ? "C" :
				category ? ObjectFileWriter::msvcBuiltinTypeCode(*category) : std::string_view{};
			if (code.empty()) {
				throw InternalError("MSVC RTTI: unknown canonical builtin type");
			}
			output() += code;
			return;
		}
		case CanonicalTypeKind::Pointer:
		case CanonicalTypeKind::LValueReference:
		case CanonicalTypeKind::RValueReference:
			if (node.kind == CanonicalTypeKind::LValueReference) {
				output() += 'A';
			} else if (node.kind == CanonicalTypeKind::RValueReference) {
				output() += "$$Q";
			}
			if (table_.node(node.child).kind != CanonicalTypeKind::Function) {
				output() += 'E';
			}
			work_.push_back({Operation::PointeeType, node.child});
			return;
		case CanonicalTypeKind::Array:
			appendArray(type, encoding);
			return;
		case CanonicalTypeKind::Function: {
			const bool has_this = node.qualifiers != CVQualifier::None || functionRefQualifier(node) != ReferenceQualifier::None;
			if (encoding == Operation::PointeeType) {
				output() += '6';
			} else {
				output() += has_this ? "$$A8@@" : "$$A6";
			}
			appendFunction(type, encoding != Operation::PointeeType && has_this);
			return;
		}
		case CanonicalTypeKind::MemberObjectPointer:
			output() += 'E';
			output() += static_cast<char>('Q' + static_cast<uint8_t>(table_.node(node.child).qualifiers));
			work_.push_back({Operation::Type, node.child});
			work_.push_back({Operation::Name, table_.memberPointerOwner(type)});
			return;
		case CanonicalTypeKind::MemberFunctionPointer:
			output() += '8';
			work_.push_back({Operation::MemberFunction, node.child});
			work_.push_back({Operation::Name, table_.memberPointerOwner(type)});
			return;
		case CanonicalTypeKind::Record:
		case CanonicalTypeKind::NestedRecord:
		case CanonicalTypeKind::TemplateSpecialization: {
			const StructTypeInfo* info = nominalTypeInfo(table_, type, node.kind).getStructInfo();
			if (info == nullptr) {
				throw InternalError("MSVC RTTI: canonical record has no published class key");
			}
			output() += info->is_union ? 'T' : info->default_access == AccessSpecifier::Private ? 'V' : 'U';
			work_.push_back({Operation::Name, type});
			return;
		}
		case CanonicalTypeKind::Enum:
			output() += "W4";
			work_.push_back({Operation::Name, type});
			return;
		default:
			throw InternalError("MSVC RTTI: canonical type kind is not encodable");
		}
	}

	CanonicalTypeTable& table_;
	std::vector<Work> work_;
	std::vector<BackReferences> contexts_;
};

std::string canonicalMsvcTypeNameForRttiClass(const TypeInfo& type_info) {
	MsvcTypeDescriptorMangler mangler(requireFrontendContext().canonicalTypes());
	return mangler.encode(canonicalTypeIdForRttiClass(type_info));
}
} // namespace

std::string ObjectFileWriter::get_or_create_canonical_typeinfo(TypeId type) {
	MsvcTypeDescriptorMangler mangler(requireFrontendContext().canonicalTypes());
	return emitMsvcTypeDescriptor(mangler.encode(type));
}

std::string ObjectFileWriter::get_or_create_type_descriptor(const TypeInfo& class_type) {
	return get_or_create_canonical_typeinfo(canonicalTypeIdForRttiClass(class_type));
}

// Get or create MSVC ??_R0 Type Descriptor symbol for a class.
// Returns the symbol name (e.g., "??_R0?AVMyClass@@@8").
// If the descriptor doesn't exist yet, it is emitted as a SELECT_ANY COMDAT.
std::string ObjectFileWriter::get_or_create_type_descriptor(std::string_view class_name) {
	// Legacy exception metadata for non-class declarators still uses spellings.
	const TypeInfo* type_info = findTypeByName(StringTable::getOrInternStringHandle(class_name));
	const StructTypeInfo* struct_info = type_info != nullptr ? type_info->getStructInfo() : nullptr;
	const char tag = struct_info == nullptr ? 'V' : (struct_info->default_access == AccessSpecifier::Private ? 'V' : 'U');
	std::string_view mangled_name = StringBuilder().append(".?A"sv).append(tag).append(class_name).append("@@"sv).commit();
	return emitMsvcTypeDescriptor(mangled_name);
}

// Shared emission path for MSVC Type Descriptors.
// `mangled_type_name` is the value stored at the tail of the descriptor (and
// whose tail — minus the leading category prefix character — appears inside
// the descriptor's symbol name between "??_R0" and "@8"). Examples:
//   class MyClass   -> mangled ".?AVMyClass@@",  symbol "??_R0?AVMyClass@@@8"
//   int             -> mangled ".H",             symbol "??_R0H@8"
//   bool            -> mangled "._N",            symbol "??_R0_N@8"
std::string ObjectFileWriter::emitMsvcTypeDescriptor(std::string_view mangled_type_name) {
	std::string type_desc_symbol = buildMsvcTypeDescriptorSymbol(mangled_type_name);

	// Check if the type descriptor was already emitted
	auto td_cache_it = symbol_index_cache_.find(type_desc_symbol);
	if (td_cache_it != symbol_index_cache_.end()) {
		auto* existing_sym = coffi_.get_symbol(td_cache_it->second);
		// Only reuse if the symbol has a definition (section_number > 0)
		if (existing_sym && existing_sym->get_section_number() > 0) {
			if (g_enable_debug_output)
				std::cerr << "Reusing existing ??_R0 Type Descriptor '" << type_desc_symbol << "'" << std::endl;
			return type_desc_symbol;
		}
	}

	std::vector<char> type_desc_data;
	type_desc_data.reserve(16 + mangled_type_name.size() + 1); // 8+8 header + name + null
	// vtable pointer (8 bytes) - null, patched by relocation below
	ObjectFileCommon::appendZeros(type_desc_data, 8);
	// spare pointer (8 bytes) - null
	ObjectFileCommon::appendZeros(type_desc_data, 8);
	// mangled name (null-terminated)
	for (char c : mangled_type_name)
		type_desc_data.push_back(c);
	type_desc_data.push_back(0);

	const uint32_t vftable_index = get_or_create_symbol_index("??_7type_info@@6B@");
	coffi_.get_symbol(vftable_index)->set_type(IMAGE_SYM_TYPE_NOT_FUNCTION);
	const ComdatReloc vftable_reloc{0, vftable_index, IMAGE_REL_AMD64_ADDR64};
	// The CRT caches the demangled name in the descriptor's spare pointer.
	const int32_t flags = IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE | IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_ALIGN_8BYTES;
	emitComdatSection(".data$", type_descriptor_section_counter_, flags, type_desc_data, std::span(&vftable_reloc, 1),
		0, IMAGE_COMDAT_SELECT_ANY, type_desc_symbol, false, 0);

	if (g_enable_debug_output)
		std::cerr << "Created ??_R0 Type Descriptor '" << type_desc_symbol << "' as COMDAT" << std::endl;

	return type_desc_symbol;
}

std::string ObjectFileWriter::get_or_create_type_descriptor(std::string_view class_name, TypeIndex type_index) {
	const TypeInfo* type_info = findRttiClassTypeInfo(class_name, type_index);
	if (type_info == nullptr) {
		throw InternalError("MSVC RTTI: class has no published TypeInfo");
	}
	return get_or_create_type_descriptor(*type_info);
}

std::string ObjectFileWriter::get_or_create_builtin_type_descriptor(TypeCategory cat) {
	std::string_view code = msvcBuiltinTypeCode(cat);
	if (code.empty()) {
		return {};
	}
	// The descriptor body is "." + code (e.g. ".H" for int, "._N" for bool).
	// buildMsvcTypeDescriptorSymbol strips the leading '.', so the resulting
	// symbol name is e.g. "??_R0H@8" / "??_R0_N@8".
	std::string_view mangled_type_name = StringBuilder()
											 .append("."sv)
											 .append(code)
											 .commit();
	return emitMsvcTypeDescriptor(mangled_type_name);
}

std::string ObjectFileWriter::get_or_create_type_descriptor_for_spelling(std::string_view type_name) {
	if (auto cat = typeCategoryFromName(type_name)) {
		std::string builtin_symbol = get_or_create_builtin_type_descriptor(*cat);
		if (!builtin_symbol.empty()) {
			return builtin_symbol;
		}
	}
	return get_or_create_type_descriptor(type_name);
}

// Helper: get or create symbol index for a function name (cached for O(1) repeated lookups)
uint32_t ObjectFileWriter::get_or_create_symbol_index(std::string_view symbol_name) {
	auto findDefinedSymbolIndex = [&](std::string_view name) -> std::optional<uint32_t> {
		auto* defined_symbol = coffi_.get_symbol(name);
		if (defined_symbol != nullptr && defined_symbol->get_section_number() > 0) {
			return defined_symbol->get_index();
		}
		return std::nullopt;
	};

	if (auto defined_index = findDefinedSymbolIndex(symbol_name); defined_index.has_value()) {
		symbol_index_cache_.insert_or_assign(std::string(symbol_name), *defined_index);
		return *defined_index;
	}

	auto cache_it = symbol_index_cache_.find(symbol_name);
	if (cache_it != symbol_index_cache_.end()) {
		if (g_enable_debug_output)
			std::cerr << "    DEBUG get_or_create_symbol_index: Cache hit for '" << symbol_name
					  << "' at file index " << cache_it->second << std::endl;
		return cache_it->second;
	}

	// Reuse an existing UNDEF instead of creating a second external with the
	// same name. Native COMDAT text relocs may have created it before the
	// defining symbol is emitted.
	auto* existing_symbol = coffi_.get_symbol(symbol_name);
	if (existing_symbol != nullptr) {
		uint32_t file_index = existing_symbol->get_index();
		symbol_index_cache_.insert_or_assign(std::string(symbol_name), file_index);
		return file_index;
	}

	// Symbol doesn't exist, create it as an external reference
	if (g_enable_debug_output)
		std::cerr << "    DEBUG get_or_create_symbol_index: Creating new symbol '" << symbol_name << "'" << std::endl;
	auto symbol = coffi_.add_symbol(symbol_name);
	symbol->set_type(IMAGE_SYM_TYPE_FUNCTION);
	symbol->set_storage_class(IMAGE_SYM_CLASS_EXTERNAL);
	symbol->set_section_number(0);  // External reference
	symbol->set_value(0);

	uint32_t file_index = symbol->get_index();
	symbol_index_cache_.insert_or_assign(std::string(symbol_name), file_index);
	if (g_enable_debug_output)
		std::cerr << "    DEBUG get_or_create_symbol_index: Created new symbol at file index " << file_index
				  << " for '" << symbol_name << "'" << std::endl;
	return file_index;
}
