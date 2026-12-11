#pragma once

#if defined(__clang__)
// Clang compiler
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winconsistent-missing-override"
#endif

#include "CodeViewDebug.h"
#include "AstNodeTypes.h"
#include "ObjectFileCommon.h"
#include "NameMangling.h"
#include "ManglingTelemetry.h"
#include <string>
#include <string_view>
#include <span>
#include <array>
#include <chrono>
#include <optional>
#include <iostream>
#include <iomanip>
#include <functional>
#include <unordered_map>
#include <vector>
#include <algorithm>
#include <numeric>
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#endif
#include "coffi/coffi.hpp"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

extern bool g_enable_debug_output;

// Additional COFF relocation types not defined in COFFI
#ifndef IMAGE_REL_AMD64_SECREL
#define IMAGE_REL_AMD64_SECREL 0x000B  // 32 bit offset from base of section containing target
#endif
#ifndef IMAGE_REL_AMD64_SECTION
#define IMAGE_REL_AMD64_SECTION 0x000A  // Section index
#endif
#ifndef IMAGE_REL_AMD64_ADDR64
#define IMAGE_REL_AMD64_ADDR64 0x0001  // 64-bit absolute address
#endif
#ifndef IMAGE_REL_AMD64_REL32
#define IMAGE_REL_AMD64_REL32 0x0004 // 32-bit relative address from byte following reloc
#endif
#ifndef IMAGE_REL_AMD64_ADDR32NB
#define IMAGE_REL_AMD64_ADDR32NB 0x0003 // 32-bit address w/o image base (RVA).
#endif

enum class SectionType : unsigned char {
	TEXT,
	DATA,
	BSS,
	RDATA,
	DRECTVE,
	XDATA,
	PDATA,
	DEBUG_S,
	DEBUG_T,
	LLVM_ADDRSIG,

	Count
};

class ObjectFileWriter {
public:
	// Constants for RTTI and exception handling
	static constexpr size_t POINTER_SIZE = 8;  // 64-bit pointers on x64

	// Use shared structures from ObjectFileCommon
	using FunctionSignature = ObjectFileCommon::FunctionSignature;
	using CatchHandlerInfo = ObjectFileCommon::CatchHandlerInfo;
	using UnwindMapEntryInfo = ObjectFileCommon::UnwindMapEntryInfo;
	using TryBlockInfo = ObjectFileCommon::TryBlockInfo;
	using SehExceptHandlerInfo = ObjectFileCommon::SehExceptHandlerInfo;
	using SehFinallyHandlerInfo = ObjectFileCommon::SehFinallyHandlerInfo;
	using SehTryBlockInfo = ObjectFileCommon::SehTryBlockInfo;
	using BaseClassDescriptorInfo = ObjectFileCommon::BaseClassDescriptorInfo;

	// Helper: Add a COFF section auxiliary symbol (format 5) to a symbol
	static void addSectionAuxSymbol(COFFI::symbol* sym, COFFI::section* section) {
		COFFI::auxiliary_symbol_record_5 aux = {};
		aux.length = 0;
		aux.number_of_relocations = 0;
		aux.number_of_linenumbers = 0;
		aux.check_sum = 0;
		aux.number = static_cast<uint16_t>(section->get_index() + 1);
		aux.selection = 0;
		COFFI::auxiliary_symbol_record aux_record;
		std::memcpy(aux_record.value, &aux, sizeof(aux_record.value));
		sym->get_auxiliary_symbols().push_back(aux_record);
		// COFFI calculates the file-header symbol count before serializing the
		// auxiliary records, so the final symbol must carry this count already.
		sym->set_aux_symbols_number(1);
	}

	ObjectFileWriter() {
		if (g_enable_debug_output)
			std::cerr << "Creating simplified ObjectFileWriter for debugging..." << std::endl;

		coffi_.create(COFFI::COFFI_ARCHITECTURE_PE);
		coffi_.get_header()->set_machine(IMAGE_FILE_MACHINE_AMD64);

		// Set flags for object file (not executable)
		// For x64 object files, we typically set IMAGE_FILE_LARGE_ADDRESS_AWARE
		coffi_.get_header()->set_flags(IMAGE_FILE_LARGE_ADDRESS_AWARE);

		auto now = std::chrono::system_clock::now();
		std::time_t current_time_t = std::chrono::system_clock::to_time_t(now);
		coffi_.get_header()->set_time_data_stamp(static_cast<uint32_t>(current_time_t));

		// Add text section first to match Clang order
		auto section_text = coffi_.add_section(".text");
		section_text->set_flags(IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ | IMAGE_SCN_CNT_CODE | IMAGE_SCN_ALIGN_16BYTES);
		sectiontype_to_index[SectionType::TEXT] = section_text->get_index();
		sectiontype_to_name[SectionType::TEXT] = ".text";

		// Add section symbol for .text
		auto symbol_text_main = coffi_.add_symbol(".text");
		symbol_text_main->set_type(IMAGE_SYM_TYPE_NOT_FUNCTION);
		symbol_text_main->set_storage_class(IMAGE_SYM_CLASS_STATIC);
		symbol_text_main->set_section_number(section_text->get_index() + 1);
		symbol_text_main->set_value(0);

		// Add auxiliary symbol for .text section (format 5)
		addSectionAuxSymbol(symbol_text_main, section_text);

		auto section_drectve = add_section(".drectve", IMAGE_SCN_ALIGN_1BYTES | IMAGE_SCN_LNK_INFO | IMAGE_SCN_LNK_REMOVE, SectionType::DRECTVE);
		section_drectve->append_data(" /DEFAULTLIB:\"LIBCMT\" /DEFAULTLIB:\"OLDNAMES\""); // MSVC also contains '/DEFAULTLIB:\"OLDNAMES\" ', but it doesn't seem to be needed?
		auto symbol_drectve = coffi_.add_symbol(".drectve");
		symbol_drectve->set_type(IMAGE_SYM_TYPE_NOT_FUNCTION);
		symbol_drectve->set_storage_class(IMAGE_SYM_CLASS_STATIC);
		symbol_drectve->set_section_number(section_drectve->get_index() + 1);
		symbol_drectve->set_value(0);

		// Add auxiliary symbol for .drectve section
		addSectionAuxSymbol(symbol_drectve, section_drectve);

		// Add .data section
		auto section_data = add_section(".data", IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE | IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_ALIGN_8BYTES, SectionType::DATA);
		auto symbol_data = coffi_.add_symbol(".data");
		symbol_data->set_type(IMAGE_SYM_TYPE_NOT_FUNCTION);
		symbol_data->set_storage_class(IMAGE_SYM_CLASS_STATIC);
		symbol_data->set_section_number(section_data->get_index() + 1);
		symbol_data->set_value(0);

		// Add auxiliary symbol for .data section
		addSectionAuxSymbol(symbol_data, section_data);

		// Add .bss section
		auto section_bss = add_section(".bss", IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE | IMAGE_SCN_CNT_UNINITIALIZED_DATA | IMAGE_SCN_ALIGN_8BYTES, SectionType::BSS);
		auto symbol_bss = coffi_.add_symbol(".bss");
		symbol_bss->set_type(IMAGE_SYM_TYPE_NOT_FUNCTION);
		symbol_bss->set_storage_class(IMAGE_SYM_CLASS_STATIC);
		symbol_bss->set_section_number(section_bss->get_index() + 1);
		symbol_bss->set_value(0);

		// Add auxiliary symbol for .bss section
		addSectionAuxSymbol(symbol_bss, section_bss);

		// Add .rdata section (read-only data for string literals and constants)
		auto section_rdata = add_section(".rdata", IMAGE_SCN_MEM_READ | IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_ALIGN_16BYTES, SectionType::RDATA);
		auto symbol_rdata = coffi_.add_symbol(".rdata");
		symbol_rdata->set_type(IMAGE_SYM_TYPE_NOT_FUNCTION);
		symbol_rdata->set_storage_class(IMAGE_SYM_CLASS_STATIC);
		symbol_rdata->set_section_number(section_rdata->get_index() + 1);
		symbol_rdata->set_value(0);

		// Add auxiliary symbol for .rdata section
		addSectionAuxSymbol(symbol_rdata, section_rdata);

		// Add debug sections to match Clang order
		auto section_debug_s = coffi_.add_section(".debug$S");
		section_debug_s->set_flags(IMAGE_SCN_MEM_READ | IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_ALIGN_4BYTES | IMAGE_SCN_MEM_DISCARDABLE);
		sectiontype_to_index[SectionType::DEBUG_S] = section_debug_s->get_index();
		sectiontype_to_name[SectionType::DEBUG_S] = ".debug$S";

		// Add section symbol for .debug$S
		auto symbol_debug_s = coffi_.add_symbol(".debug$S");
		symbol_debug_s->set_type(IMAGE_SYM_TYPE_NOT_FUNCTION);
		symbol_debug_s->set_storage_class(IMAGE_SYM_CLASS_STATIC);
		symbol_debug_s->set_section_number(section_debug_s->get_index() + 1);
		symbol_debug_s->set_value(0);

		// Add auxiliary symbol for .debug$S section
		addSectionAuxSymbol(symbol_debug_s, section_debug_s);

		auto section_debug_t = coffi_.add_section(".debug$T");
		section_debug_t->set_flags(IMAGE_SCN_MEM_READ | IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_ALIGN_4BYTES | IMAGE_SCN_MEM_DISCARDABLE);
		sectiontype_to_index[SectionType::DEBUG_T] = section_debug_t->get_index();
		sectiontype_to_name[SectionType::DEBUG_T] = ".debug$T";

		// Add section symbol for .debug$T
		auto symbol_debug_t = coffi_.add_symbol(".debug$T");
		symbol_debug_t->set_type(IMAGE_SYM_TYPE_NOT_FUNCTION);
		symbol_debug_t->set_storage_class(IMAGE_SYM_CLASS_STATIC);
		symbol_debug_t->set_section_number(section_debug_t->get_index() + 1);
		symbol_debug_t->set_value(0);

		// Add auxiliary symbol for .debug$T section
		addSectionAuxSymbol(symbol_debug_t, section_debug_t);

		// Add .xdata section (exception handling data)
		auto section_xdata = add_section(".xdata", IMAGE_SCN_MEM_READ | IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_ALIGN_4BYTES, SectionType::XDATA);
		auto symbol_xdata = coffi_.add_symbol(".xdata");
		symbol_xdata->set_type(IMAGE_SYM_TYPE_NOT_FUNCTION);
		symbol_xdata->set_storage_class(IMAGE_SYM_CLASS_STATIC);
		symbol_xdata->set_section_number(section_xdata->get_index() + 1);
		symbol_xdata->set_value(0);

		// Add auxiliary symbol for .xdata section
		addSectionAuxSymbol(symbol_xdata, section_xdata);

		// Add .pdata section (procedure data for exception handling)
		auto section_pdata = add_section(".pdata", IMAGE_SCN_MEM_READ | IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_ALIGN_4BYTES, SectionType::PDATA);
		auto symbol_pdata = coffi_.add_symbol(".pdata");
		symbol_pdata->set_type(IMAGE_SYM_TYPE_NOT_FUNCTION);
		symbol_pdata->set_storage_class(IMAGE_SYM_CLASS_STATIC);
		symbol_pdata->set_section_number(section_pdata->get_index() + 1);
		symbol_pdata->set_value(0);

		// Add auxiliary symbol for .pdata section
		addSectionAuxSymbol(symbol_pdata, section_pdata);

		// Add .llvm_addrsig section (LLVM address significance table)
		auto section_llvm_addrsig = add_section(".llvm_addrsig", IMAGE_SCN_LNK_REMOVE | IMAGE_SCN_ALIGN_1BYTES, SectionType::LLVM_ADDRSIG);
		auto symbol_llvm_addrsig = coffi_.add_symbol(".llvm_addrsig");
		symbol_llvm_addrsig->set_type(IMAGE_SYM_TYPE_NOT_FUNCTION);
		symbol_llvm_addrsig->set_storage_class(IMAGE_SYM_CLASS_STATIC);
		symbol_llvm_addrsig->set_section_number(section_llvm_addrsig->get_index() + 1);
		symbol_llvm_addrsig->set_value(0);

		// Add auxiliary symbol for .llvm_addrsig section
		addSectionAuxSymbol(symbol_llvm_addrsig, section_llvm_addrsig);

		if (g_enable_debug_output)
			std::cerr << "Simplified ObjectFileWriter created successfully" << std::endl;
	}

	COFFI::section* add_section(const std::string& section_name, int32_t flags, std::optional<SectionType> section_type) {
		COFFI::section* section = coffi_.add_section(section_name);
		section->set_flags(flags);
		if (section_type.has_value()) {
			sectiontype_to_index[*section_type] = section->get_index();
			sectiontype_to_name[*section_type] = section_name;
		}
		return section;
	}

	void write(const std::string& filename) {
		try {
			// Skip debug info for now
			if (g_enable_debug_output)
				std::cerr << "Starting coffi_.save..." << std::endl;
			if (g_enable_debug_output)
				std::cerr << "Number of sections: " << coffi_.get_sections().get_count() << std::endl;
			if (g_enable_debug_output)
				std::cerr << "Number of symbols: " << coffi_.get_symbols()->size() << std::endl;

			// Print section info
			for (size_t i = 0; i < coffi_.get_sections().get_count(); ++i) {
				auto section = coffi_.get_sections()[i];
				// Note: COFFI has a bug where section names are not stored correctly, so we use our mapping
				std::string section_name = "unknown";
				for (const auto& [type, name] : sectiontype_to_name) {
					if (sectiontype_to_index[type] == static_cast<int>(i)) {
						section_name = name;
						break;
					}
				}
				auto data_size = section->get_data_size();
				if (g_enable_debug_output)
					std::cerr << "Section " << i << ": '" << section_name << "'"
							  << " size=" << data_size
							  << " flags=0x" << std::hex << section->get_flags() << std::dec
							  << " reloc_count=" << section->get_reloc_count()
							  << " reloc_offset=" << section->get_reloc_offset();

				// For .data section (index 2), check data
				if (section_name == ".data") {
					if (g_enable_debug_output)
						std::cerr << " <<< DATA SECTION";
				}
				// For .pdata section, check relocations
				if (section_name == ".pdata") {
					if (g_enable_debug_output)
						std::cerr << " <<< PDATA SECTION";
				}
				if (g_enable_debug_output)
					std::cerr << std::endl;
			}

			// Print symbol info
			auto symbols = coffi_.get_symbols();
			for (size_t i = 0; i < symbols->size(); ++i) {
				auto symbol = (*symbols)[i];
				if (g_enable_debug_output)
					std::cerr << "Symbol " << i << ": " << symbol.get_name()
							  << " section=" << symbol.get_section_number()
							  << " value=0x" << std::hex << symbol.get_value() << std::dec << std::endl;
			}

			bool success = coffi_.save(filename);
			if (g_enable_debug_output)
				std::cerr << "COFFI save returned: " << (success ? "true" : "FALSE") << std::endl;

			// Verify the file was written correctly by checking size
			std::ifstream check_file(filename, std::ios::binary | std::ios::ate);
			if (check_file.is_open()) {
				auto file_size = check_file.tellg();
				if (g_enable_debug_output)
					std::cerr << "Written file size: " << file_size << " bytes\n";
				check_file.close();
			}

			if (success) {
				if (g_enable_debug_output)
					std::cerr << "Object file written successfully!" << std::endl;
			} else {
				if (g_enable_debug_output)
					std::cerr << "COFFI save failed!" << std::endl;
				throw std::runtime_error("Failed to save object file with both COFFI and manual fallback");
			}
		} catch (const std::exception& e) {
			if (g_enable_debug_output)
				std::cerr << "Error writing object file: " << e.what() << std::endl;
			throw;
		}
	}

private:
	// Keep full manglings for codegen and use the linker spelling for the COFF name table.
	static constexpr size_t long_name_threshold = 4096;
	using MsvcNameHashBuffer = std::array<char, 37>; // optional escape, ??@, 32 hex digits, and @
	static std::string_view hashMsvcName(std::string_view name, MsvcNameHashBuffer& encoded);
	static std::string_view coffLinkerName(std::string_view name, MsvcNameHashBuffer& encoded);
	COFFI::symbol* addCoffSymbol(std::string_view name);
	COFFI::symbol* findCoffSymbol(std::string_view name);

	// Map from mangled name to function signature
	mutable std::unordered_map<std::string, ObjectFileWriter::FunctionSignature, ObjectFileCommon::StringViewHash, std::equal_to<>> function_signatures_;

	// Get Microsoft Visual C++ type code for mangling (with pointer support)
	std::string getTypeCode(const TypeSpecifierNode& type_node) const {
		std::string code;
		NameMangling::appendTypeCode(code, type_node);
		return code;
	}

public:
	// Generate Microsoft Visual C++ mangled name
	std::string generateMangledName(std::string_view name, const FunctionSignature& sig) const {
		FlashCpp::ManglingTelemetryScope telemetry_scope;
		// Special case: main function is never mangled
		if (name == "main") {
			return "main";
		}

		// C linkage functions are not mangled
		if (sig.linkage == Linkage::C) {
			return std::string(name);
		}

		// Calculate approximate size and reserve to avoid reallocations
		size_t estimated_size = 1 + name.size() + 2 + 2 + 2;	 // '?' + name + "@@" + calling_conv + return_type
		if (!sig.class_name.empty()) {
			estimated_size += 1 + sig.class_name.size();	 // '@' + class_name
		}
		estimated_size += sig.parameter_types.size() * 3;  // Rough estimate for param types
		estimated_size += 2;	 // "@Z"

		std::string mangled;
		mangled.reserve(estimated_size);

		mangled += '?';
		mangled += name;

		// Check if this is a destructor (starts with ~)
		if (name.size() > 1 && name[0] == '~') {
			// Delegate to NameMangling implementation which handles MSVC destructor logic correctly
			// (??1ClassName@@QEAA@XZ)
			if (!sig.class_name.empty()) {
				// Verify it matches class name to be safe
				std::string_view class_short_name = sig.class_name;
				size_t last_colon = class_short_name.rfind("::");
				if (last_colon != std::string_view::npos) {
					class_short_name = class_short_name.substr(last_colon + 2);
				}

				if (name.substr(1) == class_short_name) {
					// It is a destructor
					return std::string(NameMangling::generateMangledNameForDestructor(
						StringTable::getOrInternStringHandle(sig.class_name)));
				}
			}
		}

		// Check if this is a constructor (name matches class name)
		if (!sig.class_name.empty()) {
			std::string_view class_short_name = sig.class_name;
			size_t last_colon = class_short_name.rfind("::");
			if (last_colon != std::string_view::npos) {
				class_short_name = class_short_name.substr(last_colon + 2);
			}

			if (name == class_short_name) {
				// It is a constructor
				return std::string(NameMangling::generateMSVCMangledNameForConstructor(sig.class_name, sig.parameter_types, {}));
			}
		}

		// Add class name if this is a member function
		// For nested classes (e.g., "Outer::Inner"), reverse the order and use @ separators
		// Example: "Outer::Inner" becomes "@Inner@Outer"
		if (!sig.class_name.empty()) {
			std::vector<std::string_view> class_parts;
			std::string_view remaining = sig.class_name;
			size_t pos;

			// Split class_name by "::" and collect parts
			while ((pos = remaining.find("::")) != std::string_view::npos) {
				class_parts.push_back(remaining.substr(0, pos));
				remaining = remaining.substr(pos + 2);
			}
			class_parts.push_back(remaining);  // Add the last part

			// Reverse and append with @ separators (innermost to outermost)
			for (auto it = class_parts.rbegin(); it != class_parts.rend(); ++it) {
				mangled += '@';
				mangled += *it;
			}
		}

		mangled += "@@";

		// Calling convention - Y for __cdecl (non-member), Q for member (__cdecl x64)
		if (!sig.class_name.empty()) {
			if (sig.is_const) {
				mangled += "QEBA";  // const member function (__cdecl x64)
			} else {
				mangled += "QEAA";  // non-const member function (__cdecl x64)
			}
		} else {
			mangled += "YA";	 // Non-member function with __cdecl
		}

		// Return type
		mangled += getTypeCode(sig.return_type);

		// Parameter types
		for (const auto& param : sig.parameter_types) {
			mangled += getTypeCode(param);
		}

		if (sig.is_variadic) {
			mangled += "Z";	// ... ellipsis parameter
		} else {
			mangled += "@Z";	 // End of parameter list (no ellipsis)
		}

		if (g_enable_debug_output)
			std::cerr << "DEBUG generateMangledName: " << name << " -> " << mangled << "\n";
		return mangled;
	}

	// Add function signature information for proper mangling
	// Returns the mangled name for the function
	std::string addFunctionSignature(std::string_view name, const TypeSpecifierNode& return_type, std::span<const TypeSpecifierNode> parameter_types, Linkage linkage = Linkage::None, bool is_variadic = false) {
		FunctionSignature sig(return_type, parameter_types);
		sig.linkage = linkage;
		sig.is_variadic = is_variadic;
		// Generate the mangled name and use it as the key
		std::string mangled_name = generateMangledName(name, sig);
		function_signatures_[mangled_name] = sig;
		return mangled_name;
	}

	// Overload that accepts pre-computed mangled name (for function definitions from IR)
	void addFunctionSignature([[maybe_unused]] std::string_view name, const TypeSpecifierNode& return_type, std::span<const TypeSpecifierNode> parameter_types, Linkage linkage, bool is_variadic, std::string_view mangled_name, bool is_inline) {
		FunctionSignature sig(return_type, parameter_types);
		sig.linkage = linkage;
		sig.is_variadic = is_variadic;
		sig.is_inline = is_inline;
		function_signatures_[std::string(mangled_name)] = sig;
	}

	// --- Method declarations (ObjFileWriter_Symbols.cpp) ---
	struct ComdatReloc {
		uint32_t virtual_address = 0;
		uint32_t symbol_table_index = 0;
		uint32_t type = 0;
	};
	struct NamedComdatReloc {
		uint32_t virtual_address = 0;
		std::string symbol_name;
		uint32_t type = 0;
	};

	std::string addFunctionSignature(std::string_view name, const TypeSpecifierNode& return_type, std::span<const TypeSpecifierNode> parameter_types, std::string_view class_name, Linkage linkage = Linkage::None, bool is_variadic = false);
	void addFunctionSignature(std::string_view name, const TypeSpecifierNode& return_type, std::span<const TypeSpecifierNode> parameter_types, std::string_view class_name, Linkage linkage, bool is_variadic, std::string_view mangled_name, bool is_inline);
	void add_function_symbol(std::string_view mangled_name, uint32_t section_offset, uint32_t stack_space, Linkage linkage, bool is_inline);
	void emitThisAdjustingThunk(std::string_view thunk_name, std::string_view target_name, int64_t offset, X64Register this_register);
	void emitNativeVagueLinkageFunction(std::string_view mangled_name, std::span<const uint8_t> text_bytes);
	void finishNativeComdatFunction();
	void emitInlineFunctionComdats(std::span<const uint8_t> text_data);
	void add_static_text_symbol(std::string_view symbol_name, uint32_t section_offset);
	void add_data(std::span<const uint8_t> data, SectionType section_type);
	void add_data(std::span<const char> data, SectionType section_type);
	void add_relocation(uint64_t offset, std::string_view symbol_name);
	void add_relocation(uint64_t offset, std::string_view symbol_name, uint32_t relocation_type);
	void add_text_relocation(uint64_t offset, const std::string& symbol_name, uint32_t relocation_type, int64_t addend = -4);
	void add_data_relocation(std::string_view var_name, std::string_view target_name, uint32_t offset_in_symbol, int64_t addend);
	void add_pdata_relocations(uint32_t pdata_offset, std::string_view mangled_name, uint32_t xdata_offset);
	void add_xdata_relocation(uint32_t xdata_offset, std::string_view handler_name);
	void add_rdata_relocation(uint32_t rdata_offset, std::string_view symbol_name, uint32_t relocation_type = IMAGE_REL_AMD64_ADDR32NB);
	std::string mangleTypeName(const std::string& type_name) const;
	std::pair<std::string, std::string> getMsvcTypeDescriptorInfo(const std::string& type_name) const;
	std::string get_or_create_exception_throw_info(TypeCategory category, TypeId type, size_t type_size, std::string_view destructor_symbol,
		const TypeInfo* thrown_class);
	void add_debug_relocation(uint32_t offset, const std::string& symbol_name, uint32_t relocation_type);
	void add_source_file(const std::string& filename);
	void set_current_function_for_debug(const std::string& name, uint32_t file_id);
	void add_line_mapping(uint32_t code_offset, uint32_t line_number);
	void add_local_variable(const std::string& name, uint32_t type_index, uint16_t flags, std::span<const CodeView::VariableLocation> locations);
	void add_function_parameter(const std::string& name, uint32_t type_index, int32_t stack_offset);
	void update_function_length(const std::string_view manged_name, uint32_t code_length);
	void set_function_debug_range(const std::string_view manged_name, uint32_t prologue_size, uint32_t epilogue_size);
	void finalize_current_function();

	// --- Helper structs (ObjFileWriter_Debug.cpp) ---
	struct UnwindCodeResult {
		std::vector<uint8_t> codes;
		uint8_t prolog_size;
		uint8_t frame_reg_and_offset;
		uint8_t count_of_codes;
		uint32_t effective_frame_size;
	};

	struct CleanupFuncletPrologue {
		static constexpr std::array saved_gprs = {X64Register::RBP, X64Register::RBX, X64Register::RSI, X64Register::RDI,
			X64Register::R12, X64Register::R13, X64Register::R14, X64Register::R15};
		static constexpr uint8_t first_saved_xmm = 6;
		static constexpr size_t saved_xmm_count = 16 - first_saved_xmm;
		static constexpr int32_t shadow_space = 32;
		static constexpr int32_t xmm_save_size = 16;
		// Eight pushes leave RSP eight bytes off a 16-byte boundary on entry.
		static constexpr int32_t stack_size = shadow_space + saved_xmm_count * xmm_save_size + 8;

		static constexpr int32_t xmmSaveOffset(size_t index) {
			return shadow_space + static_cast<int32_t>(index) * xmm_save_size;
		}

		std::array<uint8_t, saved_gprs.size()> push_ends{};
		uint8_t allocation_end = 0;
		std::array<uint8_t, saved_xmm_count> xmm_save_ends{};
	};

	struct ScopeTableReloc {
		uint32_t begin_offset;
		uint32_t end_offset;
		uint32_t handler_offset;
		uint32_t jump_offset;
		bool needs_handler_reloc;
		bool needs_jump_reloc;
	};

	struct PendingPdataEntry {
		uint32_t begin_rva;
		uint32_t end_rva;
		uint32_t unwind_rva;
	};

	// --- Method declarations (ObjFileWriter_Debug.cpp) ---
	static void patch_xdata_u32(std::vector<char>& xdata, uint32_t offset, uint32_t value);
	static void appendLE_xdata(std::vector<char>& buf, uint32_t value);
	UnwindCodeResult build_unwind_codes(bool is_cpp, bool realigns_rbp, uint32_t stack_frame_size, uint8_t prologue_prefix_size);

	// --- Method declarations (ObjFileWriter_EH.cpp) ---
	void build_seh_scope_table(std::vector<char>& xdata, uint32_t function_start, std::span<const SehTryBlockInfo> seh_try_blocks, std::vector<ScopeTableReloc>& scope_relocs);
	void build_cpp_exception_metadata(std::vector<char>& xdata, uint32_t xdata_offset, uint32_t function_start, uint32_t function_size,
		std::string_view mangled_name, std::span<const TryBlockInfo> try_blocks, std::span<const UnwindMapEntryInfo> unwind_map, int32_t function_cleanup_state,
		uint32_t effective_frame_size, uint32_t stack_frame_size, uint32_t cpp_funcinfo_rva_field_offset, bool has_cpp_funcinfo_rva_field,
		uint32_t& cpp_funcinfo_local_offset_out, std::vector<uint32_t>& cpp_xdata_rva_field_offsets, std::vector<uint32_t>& cpp_text_rva_field_offsets);
	void emit_exception_relocations(uint32_t xdata_offset, uint32_t handler_rva_offset, bool is_seh, bool is_cpp, std::span<const ScopeTableReloc> scope_relocs, std::span<const uint32_t> cpp_xdata_rva_field_offsets, std::span<const uint32_t> cpp_text_rva_field_offsets);
	void build_pdata_entries(uint32_t function_start, uint32_t function_size, std::string_view mangled_name, std::span<const TryBlockInfo> try_blocks,
		std::span<const UnwindMapEntryInfo> unwind_map, bool is_cpp, uint32_t xdata_offset, const UnwindCodeResult& unwind_info,
		uint32_t cpp_funcinfo_local_offset, const CleanupFuncletPrologue& cleanup_prologue);

	// --- Method declarations (ObjFileWriter_RTTI.cpp) ---
	void add_function_exception_info(std::string_view mangled_name, uint32_t function_start, uint32_t function_size, std::span<const TryBlockInfo> try_blocks,
		std::span<const UnwindMapEntryInfo> unwind_map, std::span<const SehTryBlockInfo> seh_try_blocks, uint32_t stack_frame_size,
		uint8_t prologue_prefix_size, bool realigns_rbp, const CleanupFuncletPrologue& cleanup_prologue, int32_t function_cleanup_state);
	void finalize_debug_info();
	std::string_view add_string_literal(std::string_view str_content);
	void add_global_variable_data(std::string_view var_name, size_t size_in_bytes, bool is_initialized, std::span<const char> init_data, bool is_rodata,
		GlobalDataSelection selection, bool has_absolute_relocation, GlobalDataBinding binding);
	void add_vtable(std::string_view vtable_symbol, std::span<const std::string_view> function_symbols, const TypeInfo& complete_object_type,
		std::span<const BaseClassDescriptorInfo> base_class_info, std::span<const int64_t> virtual_base_offsets, TypeIndex subobject_type_index,
		int64_t offset_to_top);
	std::string get_or_create_builtin_throwinfo(TypeCategory type);
	std::string get_or_create_type_descriptor(const TypeInfo& class_type);
	std::string get_or_create_type_descriptor_for_spelling(std::string_view type_name);
	std::string get_or_create_canonical_typeinfo(TypeId type);
	static std::string_view msvcBuiltinTypeCode(TypeCategory cat);
	// MSVC ??_R0 Type Descriptor for a built-in/arithmetic type (int, float, …).
	// Produces a proper descriptor symbol (e.g. "??_R0H@8" for int) so that
	// typeid(int) yields a stable cross-TU pointer rather than a hash placeholder.
	// Returns the empty string for categories that don't have a standard MSVC
	// built-in mangling (e.g. class/enum/function).
	std::string get_or_create_builtin_type_descriptor(TypeCategory cat);
	uint32_t get_or_create_symbol_index(std::string_view symbol_name);

protected:
	COFFI::coffi coffi_;
	std::unordered_map<SectionType, std::string> sectiontype_to_name;
	std::unordered_map<SectionType, int32_t> sectiontype_to_index;
	CodeView::DebugInfoBuilder debug_builder_;

	struct PendingPdataRecord {
		uint32_t offset = 0;
		uint32_t begin_rva = 0;
		uint32_t end_rva = 0;
		uint32_t unwind_rva = 0;
	};

	struct FunctionUnwindBundle {
		std::vector<std::pair<uint32_t, uint32_t>> xdata_ranges;
		std::vector<PendingPdataRecord> pdata_records;
	};

	// Pending function info for exception handling
	struct PendingFunctionInfo {
		std::string name;
		uint32_t offset = 0;
		uint32_t length = 0;
		bool is_inline = false;
		bool natively_emitted = false;
	};
	std::vector<PendingFunctionInfo> pending_functions_;
	std::unordered_map<std::string, FunctionUnwindBundle, ObjectFileCommon::StringViewHash, std::equal_to<>> function_unwind_bundles_;

	struct PendingNativeTextReloc {
		uint32_t local_offset = 0;
		std::string symbol_name;
		uint32_t type = 0;
	};
	struct PendingNativeStaticSymbol {
		std::string name;
		uint32_t local_offset = 0;
	};
	bool native_comdat_function_active_ = false;
	uint32_t native_comdat_function_start_ = 0;
	std::string native_comdat_function_name_;
	std::vector<PendingNativeTextReloc> native_comdat_text_relocs_;
	std::vector<PendingNativeStaticSymbol> native_comdat_static_symbols_;
	COFFI::section* native_comdat_text_section_ = nullptr;
	uint32_t native_comdat_text_symbol_index_ = 0;
	uint16_t native_comdat_leader_section_number_ = 0;
	COFFI::section* native_comdat_xdata_section_ = nullptr;
	uint32_t native_comdat_xdata_symbol_index_ = 0;
	COFFI::section* native_comdat_pdata_section_ = nullptr;

	// Track functions that already have exception info to avoid duplicates
	std::vector<std::string> added_exception_functions_;

	// Track type descriptors that have been created to avoid duplicates across functions
	std::unordered_map<std::string, uint32_t, ObjectFileCommon::StringViewHash, std::equal_to<>> type_descriptor_offsets_;

	// Track generated throw-info symbols by type name
	std::unordered_map<std::string, std::string, ObjectFileCommon::StringViewHash, std::equal_to<>> throw_info_symbols_;

	// Cache for symbol name → file index lookups
	std::unordered_map<std::string, uint32_t, ObjectFileCommon::StringViewHash, std::equal_to<>> symbol_index_cache_;

	// Counter for generating unique string literal symbols
	uint64_t string_literal_counter_ = 0;
	uint32_t inline_comdat_section_counter_ = 0;
	uint32_t inline_comdat_xdata_section_counter_ = 0;
	uint32_t inline_comdat_pdata_section_counter_ = 0;
	uint32_t inline_comdat_rdata_section_counter_ = 0;
	uint32_t type_descriptor_section_counter_ = 0;
	uint32_t replaced_undef_counter_ = 0;
	std::string emitMsvcTypeDescriptor(std::string_view mangled_type_name);

	COFFI::section* emitComdatSection(std::string_view section_name_prefix, uint32_t& section_counter,
		int32_t section_flags, std::span<const char> data, std::span<const ComdatReloc> relocations,
		uint16_t associated_section_number, uint8_t comdat_selection, std::string_view external_symbol_name,
		bool external_is_function, uint32_t external_symbol_value);
	void recordFunctionXdataRange(std::string_view mangled_name, uint32_t offset, uint32_t length);
	void recordFunctionPdataEntry(std::string_view mangled_name, const PendingPdataRecord& entry);
	void beginNativeComdatFunction(std::string_view mangled_name, uint32_t unified_offset);
	bool shouldBufferNativeTextReloc(uint64_t offset);
	COFFI::section* unwindXdataSection();
	COFFI::section* unwindPdataSection();
	COFFI::symbol* unwindTextSymbol();
	COFFI::symbol* unwindXdataSymbol();
	void finalizeComdatSectionAux(COFFI::section* section);
	void emitVagueLinkageComdatRdata(std::string_view external_symbol_name, std::span<const char> data,
		std::span<const ComdatReloc> relocations, uint32_t external_symbol_value);
	void emitVagueLinkageComdatRdataNamed(std::string_view external_symbol_name, std::span<const char> data,
		std::span<const NamedComdatReloc> named_relocations, uint32_t external_symbol_value);
	void addComdatSectionRelocations(COFFI::section* section, std::span<const ComdatReloc> relocations);
	void finalizeComdatSectionRelocationCount(COFFI::section* section);
	COFFI::symbol* findComdatSectionSymbol(COFFI::section* section);
	void retargetRelocations(uint32_t old_symbol_index, uint32_t new_symbol_index);
	void neutralizeReplacedUndefSymbol(COFFI::symbol* symbol);
	COFFI::symbol* defineComdatExternalSymbol(COFFI::section* section, std::string_view symbol_name, uint32_t value,
		bool is_function, bool is_external);

	// Thread-local reusable buffer for string literal processing
	inline static thread_local std::string string_literal_buffer_;
};
