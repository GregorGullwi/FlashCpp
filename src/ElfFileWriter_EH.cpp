#include "ObjFileWriter.h"
#include "ElfFileWriter.h"
#include "StringLiteralTokenUtils.h"

// ElfFileWriter_EH.cpp - Out-of-line method definitions for ElfFileWriter
// Part of ElfFileWriter class (unity build)

void ElfFileWriter::add_function_exception_info(std::string_view mangled_name, uint32_t function_start,
												uint32_t function_size, std::span<const TryBlockInfo> try_blocks,
												[[maybe_unused]] std::span<const UnwindMapEntryInfo> unwind_map,
												std::span<const ElfFileWriter::CFIInstruction> cfi_instructions,
												std::span<const ElfFileWriter::CleanupBlockInfo> cleanup_blocks) {
	// Check if exception info has already been added for this function (O(1) with unordered_set)
	std::string mangled_name_str(mangled_name);
	if (!added_exception_functions_.insert(mangled_name_str).second) {
		if (g_enable_debug_output)
			std::cerr << "Exception info already added for function: " << mangled_name << " - skipping" << std::endl;
		return;
	}

	// Add FDE for this function (all functions get an FDE for proper unwinding)
	FDEInfo fde_info;
	fde_info.function_start_offset = function_start;
	fde_info.function_length = function_size;
	fde_info.function_symbol = std::move(mangled_name_str);
	fde_info.has_exception_handling = !try_blocks.empty() || !cleanup_blocks.empty();
	fde_info.cfi_instructions.assign(cfi_instructions.begin(), cfi_instructions.end());	// Store CFI instructions

	functions_with_fdes_.push_back(fde_info);

	// Generate LSDA if function has exception handling or cleanup landing pads
	if (fde_info.has_exception_handling) {
		LSDAGenerator::FunctionLSDAInfo lsda_info;

		// The Itanium C++ ABI requires call site entries for ALL code regions in the function,
		// not just try blocks. We need to generate entries for:
		// 1. Code before the first try block (landing_pad=0, action=0)
		// 2. Each try block (landing_pad=handler, action=action_index)
		// 3. Code between try blocks (landing_pad=0, action=0)
		// 4. Code after the last try block, up to the first landing pad (landing_pad=0, action=0)
		//
		// IMPORTANT: The call site table should NOT cover the landing pads (catch handlers) themselves!
		// Landing pads are exception handlers and should not be in the call site table.

		// Sort try blocks by start offset to process them in order
		std::vector<ObjectFileWriter::TryBlockInfo> sorted_try_blocks(try_blocks.begin(), try_blocks.end());
		std::sort(sorted_try_blocks.begin(), sorted_try_blocks.end(),
				  [](const auto& a, const auto& b) { return a.try_start_offset < b.try_start_offset; });

		// Determine function_end_offset for call site coverage.
		// The ENTIRE function must be covered by call site entries.
		// If the PC during phase-2 unwinding falls in a range not covered by
		// any call site entry, __gxx_personality_v0 calls std::terminate().
		// This includes catch handler bodies (code after __cxa_begin_catch all
		// the way to the function epilogue), which must be mapped with lpad=0
		// so that rethrows inside a catch handler propagate to the caller.
		uint32_t function_end_offset = fde_info.function_length;

		// Helper lambda to convert catch handlers for a try block into LSDA format
		auto convert_catch_handlers = [&](const ObjectFileWriter::TryBlockInfo& try_block) {
			std::vector<LSDAGenerator::CatchHandlerInfo> handlers;
			for (const auto& handler : try_block.catch_handlers) {
				LSDAGenerator::CatchHandlerInfo catch_info;
				catch_info.type_index = handler.type_index;
				catch_info.is_catch_all = handler.is_catch_all;
				if (!handler.is_catch_all && !handler.type_name.empty()) {
					catch_info.typeinfo_symbol = get_typeinfo_symbol(handler.type_name);
					if (std::find(lsda_info.type_table.begin(), lsda_info.type_table.end(),
								  catch_info.typeinfo_symbol) == lsda_info.type_table.end()) {
						lsda_info.type_table.push_back(catch_info.typeinfo_symbol);
					}
				}
				handlers.push_back(catch_info);
			}
			return handlers;
		};

		// Build non-overlapping call site regions using event-based sweep.
		// For nested try blocks, the innermost block takes priority.
		struct TryEvent {
			uint32_t offset;
			bool is_start;	   // true = start of try block, false = end
			size_t block_index;
			uint32_t end_offset; // end offset of the try block (for sorting)
		};

		std::vector<TryEvent> events;
		for (size_t i = 0; i < sorted_try_blocks.size(); i++) {
			events.push_back({sorted_try_blocks[i].try_start_offset, true, i, sorted_try_blocks[i].try_end_offset});
			events.push_back({sorted_try_blocks[i].try_end_offset, false, i, sorted_try_blocks[i].try_end_offset});
		}

		// Sort: by offset, then END events before START events at same offset,
		// then for START events at same offset: larger range (outer) before smaller (inner)
		std::sort(events.begin(), events.end(), [](const TryEvent& a, const TryEvent& b) {
			if (a.offset != b.offset)
				return a.offset < b.offset;
			if (a.is_start != b.is_start)
				return !a.is_start;	// END before START
			if (a.is_start)
				return a.end_offset > b.end_offset;	// Larger range first for START
			return a.end_offset < b.end_offset;	// Smaller range first for END
		});

		// Process events to build non-overlapping regions
		std::vector<size_t> active_stack;  // Stack of active try block indices (innermost on top)
		uint32_t region_start = 0;

		for (const auto& event : events) {
			uint32_t event_offset = std::min(event.offset, function_end_offset);
			if (event_offset > region_start) {
				// Create region [region_start, event_offset)
				LSDAGenerator::TryRegionInfo region;
				region.try_start_offset = region_start;
				region.try_length = event_offset - region_start;

				if (active_stack.empty()) {
					region.landing_pad_offset = 0;  // No handler
				} else {
					// Use innermost (top of stack) try block's handler
					const auto& block = sorted_try_blocks[active_stack.back()];
					if (!block.catch_handlers.empty()) {
						region.landing_pad_offset = block.catch_handlers[0].handler_offset;
					} else {
						region.landing_pad_offset = 0;
					}
					region.catch_handlers = convert_catch_handlers(block);
					// If no handler in the list is a catch-all, set has_cleanup so the LSDA
					// action chain includes a cleanup entry. This causes the personality to
					// enter the landing pad during phase-2 when no typed handler matches,
					// allowing the ElfCatchNoMatch code to call _Unwind_Resume.
					// (A catch-all always matches, so no "no match" case is possible when one
					// is present, and the cleanup entry would be unreachable.)
					if (!region.catch_handlers.empty()) {
						bool has_catch_all = false;
						for (const auto& h : region.catch_handlers) {
							if (h.is_catch_all) {
								has_catch_all = true;
								break;
							}
						}
						region.has_cleanup = !has_catch_all;
					}
				}

				lsda_info.try_regions.push_back(region);
				region_start = event_offset;
			}

			if (event.is_start) {
				active_stack.push_back(event.block_index);
			} else {
				// Remove this block from the active stack
				for (auto it = active_stack.begin(); it != active_stack.end(); ++it) {
					if (*it == event.block_index) {
						active_stack.erase(it);
						break;
					}
				}
			}
		}

		// Final region after all events
		if (region_start < function_end_offset) {
			LSDAGenerator::TryRegionInfo no_handler_region;
			no_handler_region.try_start_offset = region_start;
			no_handler_region.try_length = function_end_offset - region_start;
			no_handler_region.landing_pad_offset = 0;  // No handler
			lsda_info.try_regions.push_back(no_handler_region);
		}

		// Phase 2: Add cleanup block entries for function-level cleanup landing pads.
		// For regions outside try blocks (landing_pad_offset==0), redirect to the
		// cleanup LP so function-scope destructors run during stack unwinding.
		// The cleanup LP code region itself must keep landing_pad_offset=0 to
		// prevent re-entry.
		if (!cleanup_blocks.empty()) {
			if (try_blocks.empty()) {
				// Simple case: no try blocks, only cleanup.
				// Generate two entries: the cleanup region and the LP itself.
				lsda_info.try_regions.clear();
				for (const auto& cb : cleanup_blocks) {
					// Region before the cleanup LP: point to the cleanup LP
					if (cb.region_end > cb.region_start) {
						LSDAGenerator::TryRegionInfo cleanup_region;
						cleanup_region.try_start_offset = cb.region_start;
						cleanup_region.try_length = cb.region_end - cb.region_start;
						cleanup_region.landing_pad_offset = cb.cleanup_lp;
						// catch_handlers is empty → action = 0 (cleanup-only in LSDA)
						lsda_info.try_regions.push_back(cleanup_region);
					}
					// The cleanup LP code itself must have lp=0 to prevent re-entry
					if (function_end_offset > cb.cleanup_lp) {
						LSDAGenerator::TryRegionInfo lp_region;
						lp_region.try_start_offset = cb.cleanup_lp;
						lp_region.try_length = function_end_offset - cb.cleanup_lp;
						lp_region.landing_pad_offset = 0;
						lsda_info.try_regions.push_back(lp_region);
					}
				}
			} else {
				// Mixed case: both try blocks and cleanup blocks.
				// Patch existing regions with landing_pad_offset==0 that fall
				// within a cleanup block's range to point to the cleanup LP.
				// Then split any region that spans the cleanup LP boundary so
				// the LP code itself keeps landing_pad_offset=0.
				for (const auto& cb : cleanup_blocks) {
					std::vector<LSDAGenerator::TryRegionInfo> patched_regions;
					for (const auto& region : lsda_info.try_regions) {
						uint32_t r_start = region.try_start_offset;
						uint32_t r_end = r_start + region.try_length;

						if (region.landing_pad_offset != 0 || region.try_length == 0) {
							// Region already has a handler (try block) — keep as-is
							patched_regions.push_back(region);
							continue;
						}

						// Region has no handler. Check overlap with cleanup range.
						// Cleanup range: [cb.region_start, cb.region_end) → redirect to cb.cleanup_lp
						// LP code range: [cb.cleanup_lp, function_end) → keep lp=0

						// Portion before cleanup range: keep lp=0
						if (r_start < cb.region_start && r_end > cb.region_start) {
							LSDAGenerator::TryRegionInfo before;
							before.try_start_offset = r_start;
							before.try_length = cb.region_start - r_start;
							before.landing_pad_offset = 0;
							patched_regions.push_back(before);
							r_start = cb.region_start;
						}

						// Portion inside cleanup range but before LP code: redirect
						uint32_t cleanup_code_start = cb.cleanup_lp;
						if (r_start < cleanup_code_start && r_end > r_start &&
							r_start < cb.region_end) {
							uint32_t redirect_end = std::min({r_end, cleanup_code_start, cb.region_end});
							if (redirect_end > r_start) {
								LSDAGenerator::TryRegionInfo redirected;
								redirected.try_start_offset = r_start;
								redirected.try_length = redirect_end - r_start;
								redirected.landing_pad_offset = cb.cleanup_lp;
								// No catch_handlers → action = 0 (cleanup-only)
								patched_regions.push_back(redirected);
								r_start = redirect_end;
							}
						}

						// Remaining portion (LP code or beyond): keep lp=0
						if (r_start < r_end) {
							LSDAGenerator::TryRegionInfo remainder;
							remainder.try_start_offset = r_start;
							remainder.try_length = r_end - r_start;
							remainder.landing_pad_offset = 0;
							patched_regions.push_back(remainder);
						}
					}
					lsda_info.try_regions = std::move(patched_regions);
				}
			}
		}

		// Use the already-stored function symbol string to avoid creating another copy
		function_lsda_map_[fde_info.function_symbol] = lsda_info;

		if (g_enable_debug_output) {
			std::cerr << "[ELF] Function " << mangled_name << " (length=" << fde_info.function_length
					  << ") has " << try_blocks.size()
					  << " try blocks, generated " << lsda_info.try_regions.size()
					  << " call site entries" << std::endl;
		}
	}
}

// Helper: get typeinfo symbol for a type name
std::string ElfFileWriter::get_typeinfo_symbol(const std::string& type_name) const {
	// Map common type names to their typeinfo symbols (Itanium ABI mangling)
	static const std::unordered_map<std::string, std::string> typeinfo_map = {
		{"int", "_ZTIi"},
		{"char", "_ZTIc"},
		{"short", "_ZTIs"},
		{"long", "_ZTIl"},
		{"long long", "_ZTIx"},
		{"unsigned int", "_ZTIj"},
		{"unsigned char", "_ZTIh"},
		{"unsigned short", "_ZTIt"},
		{"unsigned long", "_ZTIm"},
		{"unsigned long long", "_ZTIy"},
		{"float", "_ZTIf"},
		{"double", "_ZTId"},
		{"long double", "_ZTIe"},
		{"bool", "_ZTIb"},
		{"void", "_ZTIv"},
		{"wchar_t", "_ZTIw"},
		{"char16_t", "_ZTIDs"},
		{"char32_t", "_ZTIDi"},
	};

	auto it = typeinfo_map.find(type_name);
	if (it != typeinfo_map.end()) {
		return it->second;
	}

	// A catch clause names a class; use its published canonical type identity so
	// the LSDA type table refers to the same _ZTI symbol as the throwing TU.
	const StringHandle name_handle = StringTable::getOrInternStringHandle(type_name);
	const auto class_it = getTypesByNameMap().find(name_handle);
	if (class_it == getTypesByNameMap().end() || class_it->second == nullptr || class_it->second->getStructInfo() == nullptr) {
		throw InternalError("exception type_info: catch type has no published canonical class identity");
	}
	return canonicalClassTypeinfoSymbol(requireFrontendContext().canonicalTypes(), class_it->second->getStructInfo());
}

// Additional compatibility methods
void ElfFileWriter::add_text_relocation(uint64_t offset, const std::string& symbol_name, uint32_t relocation_type, int64_t addend) {
	add_relocation(offset, symbol_name, relocation_type, addend);
}

void ElfFileWriter::add_pdata_relocations([[maybe_unused]] uint32_t pdata_offset, [[maybe_unused]] std::string_view mangled_name, [[maybe_unused]] uint32_t xdata_offset) {
	// Not needed for ELF - Windows-specific
}

void ElfFileWriter::add_xdata_relocation([[maybe_unused]] uint32_t xdata_offset, [[maybe_unused]] std::string_view handler_name) {
	// Not needed for ELF - Windows-specific
}

void ElfFileWriter::add_debug_relocation([[maybe_unused]] uint32_t offset, [[maybe_unused]] const std::string& symbol_name, [[maybe_unused]] uint32_t relocation_type) {
	// Placeholder for DWARF relocations
}

// Exception handling - .eh_frame generation
// (CFIInstruction defined above, before add_function_exception_info)

// FDE (Frame Description Entry) information for a function

// Track all functions that need FDEs

// Track offset of personality routine pointer in .eh_frame (for relocation)

// Generate Common Information Entry (CIE) for .eh_frame
void ElfFileWriter::generate_eh_frame_cie(std::vector<uint8_t>& eh_frame_data, bool has_exception_handlers) {
	// CIE header structure (x86-64 System V ABI)

	size_t length_offset = eh_frame_data.size();

	// Length field (will be filled in at the end)
	for (int i = 0; i < 4; ++i)
		eh_frame_data.push_back(0);

	size_t cie_start = eh_frame_data.size();

	// CIE ID (0 for CIE)
	for (int i = 0; i < 4; ++i)
		eh_frame_data.push_back(0);

	// Version
	eh_frame_data.push_back(1);

	if (has_exception_handlers) {
		// Augmentation string "zPLR" (null-terminated)
		// z = has augmentation data
		// P = personality routine pointer present
		// L = LSDA encoding present
		// R = FDE encoding present
		eh_frame_data.push_back('z');
		eh_frame_data.push_back('P');
		eh_frame_data.push_back('L');
		eh_frame_data.push_back('R');
		eh_frame_data.push_back(0);
	} else {
		// Augmentation string "zR" (null-terminated) - no exception handling
		// z = has augmentation data
		// R = FDE encoding present
		eh_frame_data.push_back('z');
		eh_frame_data.push_back('R');
		eh_frame_data.push_back(0);
	}

	// Code alignment factor (1 for x86-64)
	DwarfCFI::appendULEB128(eh_frame_data, 1);

	// Data alignment factor (-8 for x86-64)
	DwarfCFI::appendSLEB128(eh_frame_data, -8);

	// Return address register (RIP = 16 on x86-64)
	DwarfCFI::appendULEB128(eh_frame_data, 16);

	// Augmentation data length (will be calculated)
	size_t aug_length_offset = eh_frame_data.size();
	eh_frame_data.push_back(0);	// Placeholder, will be updated

	size_t aug_data_start = eh_frame_data.size();

	if (has_exception_handlers) {
		// P: Personality routine encoding and pointer
		// Use indirect|pcrel|sdata4 (0x9b) - the indirect flag is required because the
		// personality routine pointer goes through a GOT entry for position-independent code
		// This encoding matches GCC/clang output and is required for proper exception unwinding
		eh_frame_data.push_back(DwarfCFI::DW_EH_PE_indirect | DwarfCFI::DW_EH_PE_pcrel | DwarfCFI::DW_EH_PE_sdata4);
		// Personality routine pointer (will need relocation to __gxx_personality_v0)
		// Store offset for relocation tracking
		personality_routine_offset_ = static_cast<uint32_t>(eh_frame_data.size());
		for (int i = 0; i < 4; ++i)
			eh_frame_data.push_back(0);	// Placeholder

		// L: LSDA encoding
		// Use pcrel|sdata4 (0x1b = PC-relative signed 4-byte) with R_X86_64_PC32 relocation
		// This is required for the linker to create .eh_frame_hdr
		eh_frame_data.push_back(DwarfCFI::DW_EH_PE_pcrel | DwarfCFI::DW_EH_PE_sdata4);
	}

	// R: FDE encoding (PC-relative signed 4-byte) - always present with 'z'
	eh_frame_data.push_back(DwarfCFI::DW_EH_PE_pcrel | DwarfCFI::DW_EH_PE_sdata4);

	// Update augmentation data length
	uint8_t aug_length = static_cast<uint8_t>(eh_frame_data.size() - aug_data_start);
	eh_frame_data[aug_length_offset] = aug_length;

	// Initial instructions
	// DW_CFA_def_cfa: RSP (reg 7) + 8
	eh_frame_data.push_back(DwarfCFI::DW_CFA_def_cfa);
	DwarfCFI::appendULEB128(eh_frame_data, 7);  // RSP
	DwarfCFI::appendULEB128(eh_frame_data, 8);  // Offset 8

	// DW_CFA_offset: RIP (reg 16) is at CFA-8
	eh_frame_data.push_back(DwarfCFI::DW_CFA_offset | 16);
	DwarfCFI::appendULEB128(eh_frame_data, 1);  // Offset 1 * -8 = -8

	// Pad to 8-byte alignment
	while ((eh_frame_data.size() - cie_start + 4) % 8 != 0) {
		eh_frame_data.push_back(DwarfCFI::DW_CFA_nop);
	}

	// Fill in length (excluding the length field itself)
	uint32_t cie_length = static_cast<uint32_t>(eh_frame_data.size() - cie_start);
	eh_frame_data[length_offset + 0] = (cie_length >> 0) & 0xff;
	eh_frame_data[length_offset + 1] = (cie_length >> 8) & 0xff;
	eh_frame_data[length_offset + 2] = (cie_length >> 16) & 0xff;
	eh_frame_data[length_offset + 3] = (cie_length >> 24) & 0xff;
}

// Generate Frame Description Entry (FDE) for a function
void ElfFileWriter::generate_eh_frame_fde(std::vector<uint8_t>& eh_frame_data,
										  uint32_t cie_offset,
										  FDEInfo& fde_info,
										  bool cie_has_lsda) {  // Non-const so we can update pc_begin_offset
	// FDE structure

	size_t length_offset = eh_frame_data.size();

	// Length field (will be filled in at the end)
	for (int i = 0; i < 4; ++i)
		eh_frame_data.push_back(0);

	size_t fde_start = eh_frame_data.size();

	// CIE pointer (offset from current location to CIE)
	uint32_t cie_pointer = static_cast<uint32_t>(fde_start - cie_offset);
	eh_frame_data.push_back((cie_pointer >> 0) & 0xff);
	eh_frame_data.push_back((cie_pointer >> 8) & 0xff);
	eh_frame_data.push_back((cie_pointer >> 16) & 0xff);
	eh_frame_data.push_back((cie_pointer >> 24) & 0xff);

	// PC begin (will be relocated - placeholder for now)
	// Record offset for relocation
	fde_info.pc_begin_offset = static_cast<uint32_t>(eh_frame_data.size());
	for (int i = 0; i < 4; ++i)
		eh_frame_data.push_back(0);

	// PC range (function length)
	eh_frame_data.push_back((fde_info.function_length >> 0) & 0xff);
	eh_frame_data.push_back((fde_info.function_length >> 8) & 0xff);
	eh_frame_data.push_back((fde_info.function_length >> 16) & 0xff);
	eh_frame_data.push_back((fde_info.function_length >> 24) & 0xff);

	// Augmentation data
	// When CIE has 'L' (LSDA pointer format), every FDE must include an LSDA pointer field.
	// For functions without exception handling, emit a null pointer (4 zero bytes, no relocation).
	if (cie_has_lsda) {
		// Augmentation data length (4 bytes for LSDA pointer)
		DwarfCFI::appendULEB128(eh_frame_data, 4);

		if (fde_info.has_exception_handling) {
			// LSDA pointer (PC-relative to .gcc_except_table)
			// Record offset for relocation
			fde_info.lsda_pointer_offset = static_cast<uint32_t>(eh_frame_data.size());
			fde_info.lsda_symbol = ".gcc_except_table";
		}
		// Emit 4 bytes: null for non-exception functions, placeholder for exception functions
		// (the placeholder will be patched by R_X86_64_PC32 relocation)
		for (int i = 0; i < 4; ++i)
			eh_frame_data.push_back(0);
	} else {
		// No LSDA in CIE - augmentation data length is 0
		DwarfCFI::appendULEB128(eh_frame_data, 0);
	}

	// Generate CFI instructions based on tracked prologue state
	// The initial state from CIE is: CFA = RSP+8, RIP at CFA-8
	// After push rbp: CFA = RSP+16, RBP at CFA-16
	// After mov rbp, rsp: CFA = RBP+16
	// After sub rsp, N: CFA still = RBP+16 (RBP-based frame)

	uint32_t last_offset = 0;
	for (const auto& cfi : fde_info.cfi_instructions) {
		// Emit DW_CFA_advance_loc if offset changed
		if (cfi.offset > last_offset) {
			uint32_t delta = cfi.offset - last_offset;
			if (delta < 64) {
				// DW_CFA_advance_loc: low 6 bits encode delta
				eh_frame_data.push_back(DwarfCFI::DW_CFA_advance_loc | (delta & 0x3f));
			} else if (delta < 256) {
				// DW_CFA_advance_loc1: 1-byte delta
				eh_frame_data.push_back(DwarfCFI::DW_CFA_advance_loc1);
				eh_frame_data.push_back(static_cast<uint8_t>(delta));
			} else {
				// DW_CFA_advance_loc2: 2-byte delta
				eh_frame_data.push_back(DwarfCFI::DW_CFA_advance_loc2);
				eh_frame_data.push_back((delta >> 0) & 0xff);
				eh_frame_data.push_back((delta >> 8) & 0xff);
			}
			last_offset = cfi.offset;
		}

		switch (cfi.type) {
		case CFIInstruction::PUSH_RBP:
			// After push rbp: CFA = RSP+16, RBP saved at CFA-16
			// DW_CFA_def_cfa_offset: 16
			eh_frame_data.push_back(DwarfCFI::DW_CFA_def_cfa_offset);
			DwarfCFI::appendULEB128(eh_frame_data, 16);
			// DW_CFA_offset: rbp at CFA-16 (factored by data_align=-8, so offset=2)
			eh_frame_data.push_back(DwarfCFI::DW_CFA_offset | 6);  // RBP = register 6
			DwarfCFI::appendULEB128(eh_frame_data, 2);  // 2 * 8 = 16
			break;

		case CFIInstruction::MOV_RSP_RBP:
			// After mov rbp, rsp: CFA = RBP+16 (use frame pointer)
			// DW_CFA_def_cfa_register: rbp
			eh_frame_data.push_back(DwarfCFI::DW_CFA_def_cfa_register);
			DwarfCFI::appendULEB128(eh_frame_data, 6);  // RBP = register 6
			break;

		case CFIInstruction::SUB_RSP:
			// After sub rsp, N: CFA still RBP+16 (no change needed when using frame pointer)
			// CFA remains based on RBP, not RSP
			break;

		case CFIInstruction::ADD_RSP:
			// Epilogue starts - no CFI change needed until pop rbp
			break;

		case CFIInstruction::POP_RBP:
			// After pop rbp: CFA = RSP+8 (back to call site state)
			// DW_CFA_def_cfa: rsp, 8
			eh_frame_data.push_back(DwarfCFI::DW_CFA_def_cfa);
			DwarfCFI::appendULEB128(eh_frame_data, 7);  // RSP = register 7
			DwarfCFI::appendULEB128(eh_frame_data, 8);  // offset 8
			break;

		case CFIInstruction::REMEMBER_STATE:
			eh_frame_data.push_back(DwarfCFI::DW_CFA_remember_state);
			break;

		case CFIInstruction::RESTORE_STATE:
			eh_frame_data.push_back(DwarfCFI::DW_CFA_restore_state);
			break;
		}
	}

	// Pad to 8-byte alignment
	while ((eh_frame_data.size() - fde_start + 4) % 8 != 0) {
		eh_frame_data.push_back(DwarfCFI::DW_CFA_nop);
	}

	// Fill in length (excluding the length field itself)
	uint32_t fde_length = static_cast<uint32_t>(eh_frame_data.size() - fde_start);
	eh_frame_data[length_offset + 0] = (fde_length >> 0) & 0xff;
	eh_frame_data[length_offset + 1] = (fde_length >> 8) & 0xff;
	eh_frame_data[length_offset + 2] = (fde_length >> 16) & 0xff;
	eh_frame_data[length_offset + 3] = (fde_length >> 24) & 0xff;
}

// Generate .eh_frame section
void ElfFileWriter::generate_eh_frame() {
	if (functions_with_fdes_.empty()) {
		// No functions with exception handling - skip .eh_frame generation
		return;
	}

	std::vector<uint8_t> eh_frame_data;

	// Check if any function has exception handling
	bool has_exception_handlers = false;
	for (const auto& fde_info : functions_with_fdes_) {
		if (fde_info.has_exception_handling) {
			has_exception_handlers = true;
			break;
		}
	}

	// Generate CIE
	uint32_t cie_offset = 0;
	generate_eh_frame_cie(eh_frame_data, has_exception_handlers);

	// Generate FDEs for each function
	for (auto& fde_info : functions_with_fdes_) {  // Non-const to update pc_begin_offset
		generate_eh_frame_fde(eh_frame_data, cie_offset, fde_info, has_exception_handlers);
	}

	// Do not terminate a relocatable object's .eh_frame: other objects' CIEs
	// and FDEs follow it at link time. A zero-length record here would stop
	// the unwinder's linear scan before those records.

	// Create .eh_frame section
	auto* eh_frame_section = elf_writer_.sections.add(".eh_frame");
	eh_frame_section->set_type(ELFIO::SHT_X86_64_UNWIND);
	eh_frame_section->set_flags(ELFIO::SHF_ALLOC);
	eh_frame_section->set_addr_align(8);
	eh_frame_section->set_data(reinterpret_cast<const char*>(eh_frame_data.data()),
							   eh_frame_data.size());

	// Create .rela.eh_frame section for relocations
	auto* rela_eh_frame = elf_writer_.sections.add(".rela.eh_frame");
	rela_eh_frame->set_type(ELFIO::SHT_RELA);
	rela_eh_frame->set_flags(ELFIO::SHF_INFO_LINK);
	rela_eh_frame->set_info(eh_frame_section->get_index());
	rela_eh_frame->set_link(symtab_section_->get_index());
	rela_eh_frame->set_addr_align(8);
	rela_eh_frame->set_entry_size(elf_writer_.get_default_entry_size(ELFIO::SHT_RELA));

	// Create relocation accessor for .eh_frame
	auto rela_accessor = std::make_unique<ELFIO::relocation_section_accessor>(
		elf_writer_, rela_eh_frame);

	// Add relocation for personality routine pointer in CIE
	// Emit this before the FDE relocations so .rela.eh_frame is in increasing
	// offset order. GNU ld scans CIE/FDE records and relocations together;
	// putting this CIE relocation last disables its .eh_frame_hdr table.
	// The personality encoding is indirect (0x9b = indirect|pcrel|sdata4), which means:
	// - The pointer in .eh_frame is NOT the address of __gxx_personality_v0
	// - Instead, it's a PC-relative pointer to a GOT-like entry that CONTAINS the address
	// - We create .data.DW.ref.__gxx_personality_v0 section for this purpose
	if (personality_routine_offset_ > 0) {
		auto* accessor = getSymbolAccessor();
		if (accessor) {
			// Step 1: Create .data.DW.ref.__gxx_personality_v0 section
			// This section holds 8 bytes that will contain the personality routine address
			auto* personality_ref_section = elf_writer_.sections.add(".data.DW.ref.__gxx_personality_v0");
			personality_ref_section->set_type(ELFIO::SHT_PROGBITS);
			personality_ref_section->set_flags(ELFIO::SHF_ALLOC | ELFIO::SHF_WRITE);
			personality_ref_section->set_addr_align(8);

			// Section data: 8 zero bytes (will be filled by linker via R_X86_64_64 relocation)
			std::vector<uint8_t> ref_data(8, 0);
			personality_ref_section->set_data(reinterpret_cast<const char*>(ref_data.data()), ref_data.size());

			// Step 2: Add __gxx_personality_v0 as undefined external symbol
			accessor->add_symbol(*string_accessor_, "__gxx_personality_v0",
								 0, 0, ELFIO::STB_GLOBAL, ELFIO::STT_NOTYPE,
								 ELFIO::STV_DEFAULT, 0);
			ELFIO::Elf_Xword personality_sym_index = accessor->get_symbols_num() - 1;

			// Step 3: Add DW.ref.__gxx_personality_v0 symbol (weak, hidden) pointing to the ref section
			accessor->add_symbol(*string_accessor_, "DW.ref.__gxx_personality_v0",
								 0, 8, ELFIO::STB_WEAK, ELFIO::STT_OBJECT,
								 ELFIO::STV_HIDDEN, personality_ref_section->get_index());
			ELFIO::Elf_Xword dw_ref_sym_index = accessor->get_symbols_num() - 1;

			// Step 4: Create .rela.data.DW.ref.__gxx_personality_v0 for the R_X86_64_64 relocation
			auto* rela_personality_ref = elf_writer_.sections.add(".rela.data.DW.ref.__gxx_personality_v0");
			rela_personality_ref->set_type(ELFIO::SHT_RELA);
			rela_personality_ref->set_flags(ELFIO::SHF_INFO_LINK);
			rela_personality_ref->set_info(personality_ref_section->get_index());
			rela_personality_ref->set_link(symtab_section_->get_index());
			rela_personality_ref->set_addr_align(8);
			rela_personality_ref->set_entry_size(elf_writer_.get_default_entry_size(ELFIO::SHT_RELA));

			// Add R_X86_64_64 relocation from ref section to __gxx_personality_v0
			ELFIO::relocation_section_accessor rela_ref_accessor(elf_writer_, rela_personality_ref);
			rela_ref_accessor.add_entry(0,  // offset within the ref section
										static_cast<ELFIO::Elf_Word>(personality_sym_index),
										ELFIO::R_X86_64_64,
										0);

			// Step 5: Add R_X86_64_PC32 relocation in .eh_frame to DW.ref.__gxx_personality_v0
			rela_accessor->add_entry(personality_routine_offset_,
									 static_cast<ELFIO::Elf_Word>(dw_ref_sym_index),
									 ELFIO::R_X86_64_PC32,
									 0);
		}
	}

	// Add relocations for each FDE's PC begin field
	// Build symbol cache once before the loop to avoid O(N²) symbol lookups
	buildSymbolIndexCache();
	const ELFIO::Elf_Word text_sym_index = lookupSymbolIndex(".text");
	if (text_sym_index == 0) {
		throw InternalError(".text section symbol is missing for unwind records");
	}
	// Cache the .gcc_except_table symbol index (looked up at most once)
	ELFIO::Elf_Word gcc_except_table_sym_index = 0;
	bool found_except_table = false;

	for (const auto& fde_info : functions_with_fdes_) {
		// R_X86_64_PC32: PC-relative 32-bit signed (S + A - P)
		// where S = symbol value, A = addend, P = place (offset being relocated)
		// An FDE describes this object's actual code, not the linker's chosen
		// definition of a weak function. Keep it local even when another TU's
		// definition wins, otherwise duplicate FDEs describe the same address.
		rela_accessor->add_entry(fde_info.pc_begin_offset,
								 text_sym_index,
								 ELFIO::R_X86_64_PC32,
								 static_cast<ELFIO::Elf_Sxword>(fde_info.function_start_offset));

		// Add LSDA relocation if function has exception handling
		if (fde_info.has_exception_handling && fde_info.lsda_pointer_offset > 0) {
			// Locate .gcc_except_table symbol index (cached after first lookup)
			if (!found_except_table) {
				gcc_except_table_sym_index = lookupSymbolIndex(".gcc_except_table");
				if (gcc_except_table_sym_index != 0) {
					found_except_table = true;
				} else {
					// Add section symbol for .gcc_except_table
					auto* except_section = getSectionByName(".gcc_except_table");
					if (except_section) {
						gcc_except_table_sym_index = addLocalSectionSymbol(*except_section);
						found_except_table = gcc_except_table_sym_index != 0;
					}
				}
			}

			// Add R_X86_64_PC32 relocation for LSDA pointer (pcrel|sdata4 encoding)
			if (g_enable_debug_output) {
				std::cerr << "[DEBUG] LSDA relocation for " << fde_info.function_symbol
						  << ": offset=" << fde_info.lsda_pointer_offset
						  << " lsda_offset=" << fde_info.lsda_offset << std::endl;
			}
			rela_accessor->add_entry(fde_info.lsda_pointer_offset,
									 static_cast<ELFIO::Elf_Word>(gcc_except_table_sym_index),
									 ELFIO::R_X86_64_PC32,
									 static_cast<ELFIO::Elf_Sxword>(fde_info.lsda_offset));
		}
	}

	if (g_enable_debug_output) {
		std::cerr << "Generated .eh_frame section with " << functions_with_fdes_.size()
				  << " FDEs (" << eh_frame_data.size() << " bytes)" << std::endl;
	}
}

// Map to store LSDA info for each function

// Generate .gcc_except_table section
void ElfFileWriter::generate_gcc_except_table() {
	if (function_lsda_map_.empty()) {
		// No functions with exception handling
		return;
	}

	std::vector<uint8_t> gcc_except_table_data;
	std::vector<std::pair<uint32_t, std::string>> all_type_table_relocations;
	LSDAGenerator generator;

	// Generate LSDA for each function IN THE ORDER THEY APPEAR IN functions_with_fdes_
	// This ensures the LSDA offsets match the FDE order (critical for correct .eh_frame relocations)
	// Using unordered_map iteration order would break the LSDA-to-FDE mapping!
	for (auto& fde_info : functions_with_fdes_) {
		auto it = function_lsda_map_.find(fde_info.function_symbol);
		if (it == function_lsda_map_.end()) {
			// Function has no exception handling - no LSDA needed
			continue;
		}

		uint32_t lsda_offset = static_cast<uint32_t>(gcc_except_table_data.size());
		fde_info.lsda_offset = lsda_offset;

		auto result = generator.generate(it->second);

		// Adjust relocation offsets to be relative to .gcc_except_table start
		for (const auto& [offset, symbol] : result.type_table_relocations) {
			all_type_table_relocations.push_back({lsda_offset + offset, symbol});
		}

		gcc_except_table_data.insert(gcc_except_table_data.end(),
									 result.data.begin(), result.data.end());
	}

	// Create .gcc_except_table section
	auto* except_section = elf_writer_.sections.add(".gcc_except_table");
	except_section->set_type(ELFIO::SHT_PROGBITS);
	except_section->set_flags(ELFIO::SHF_ALLOC);
	except_section->set_addr_align(4);
	except_section->set_data(reinterpret_cast<const char*>(gcc_except_table_data.data()),
							 gcc_except_table_data.size());
	section_name_cache_[".gcc_except_table"] = except_section;

	// Local section symbol so generate_eh_frame() can find this section
	// without a full rebuild. Must not be STB_WEAK: same-named weaks merge
	// across TUs and one object's FDEs then point at another object's LSDA.
	addLocalSectionSymbol(*except_section);

	// For indirect encoding (0x9b), we need to:
	// 1. Append 8-byte typeinfo pointer slots to this object's .data
	// 2. Add R_X86_64_64 relocations from .data to typeinfo symbols
	// 3. Add R_X86_64_PC32 relocations from LSDA type table to .data entries
	if (g_enable_debug_output) {
		std::cerr << "[DEBUG] all_type_table_relocations.size() = " << all_type_table_relocations.size() << std::endl;
	}
	if (!all_type_table_relocations.empty()) {
		if (!data_section_) {
			throw std::runtime_error(".data section is missing");
		}
		uint32_t typeinfo_base = static_cast<uint32_t>(data_section_->get_size());
		if (typeinfo_base % 8 != 0) {
			const uint32_t pad = 8 - (typeinfo_base % 8);
			std::vector<char> zeros(pad, 0);
			data_section_->append_data(zeros.data(), zeros.size());
			typeinfo_base += pad;
		}
		std::vector<uint8_t> typeinfo_data(all_type_table_relocations.size() * 8, 0);
		data_section_->append_data(reinterpret_cast<const char*>(typeinfo_data.data()),
			typeinfo_data.size());

		const ELFIO::Elf_Word data_section_sym_index = lookupSymbolIndex(".data");
		if (data_section_sym_index == 0) {
			throw std::runtime_error(".data section symbol is missing");
		}

		// Create .rela.data for typeinfo R_X86_64_64 relocations
		getOrCreateRelocationSection(".data");
		ELFIO::relocation_section_accessor* rela_data_ptr = getRelocationAccessor(".rela.data");
		if (!rela_data_ptr) {
			throw std::runtime_error(".rela.data accessor is missing");
		}
		ELFIO::relocation_section_accessor& rela_data_accessor = *rela_data_ptr;

		// Create .rela.gcc_except_table for LSDA type table R_X86_64_PC32 relocations
		getOrCreateRelocationSection(".gcc_except_table");
		ELFIO::relocation_section_accessor* rela_except_ptr = getRelocationAccessor(".rela.gcc_except_table");
		if (!rela_except_ptr) {
			throw std::runtime_error(".rela.gcc_except_table accessor is missing");
		}
		ELFIO::relocation_section_accessor& rela_except_accessor = *rela_except_ptr;

		auto* sym_accessor_ptr = getSymbolAccessor();
		if (!sym_accessor_ptr) {
			throw std::runtime_error("Symbol table is not initialized");
		}
		ELFIO::symbol_section_accessor& sym_accessor = *sym_accessor_ptr;
		uint32_t data_offset = 0;
		// Build symbol cache once before the loop to avoid O(N²) typeinfo symbol lookups
		buildSymbolIndexCache();
		for (const auto& [lsda_offset, symbol] : all_type_table_relocations) {
			// Find or add the typeinfo symbol using cache (O(1))
			ELFIO::Elf_Xword typeinfo_sym_index = 0;
			auto cache_it = symbol_index_cache_.find(symbol);
			if (cache_it != symbol_index_cache_.end()) {
				typeinfo_sym_index = cache_it->second;
			} else {
				// Add as undefined external symbol
				sym_accessor.add_symbol(*string_accessor_, symbol.c_str(),
										 0, 0, ELFIO::STB_GLOBAL, ELFIO::STT_NOTYPE,
										 ELFIO::STV_DEFAULT, 0);
				typeinfo_sym_index = sym_accessor.get_symbols_num() - 1;
				symbol_index_cache_[symbol] = static_cast<ELFIO::Elf_Word>(typeinfo_sym_index);
			}

			// Add R_X86_64_64 relocation from .data to typeinfo symbol
			rela_data_accessor.add_entry(typeinfo_base + data_offset,
										  static_cast<ELFIO::Elf_Word>(typeinfo_sym_index),
										  ELFIO::R_X86_64_64,
										  0);

			// Add R_X86_64_PC32 relocation from LSDA type table to .data entry
			rela_except_accessor.add_entry(lsda_offset,
											data_section_sym_index,
											ELFIO::R_X86_64_PC32,
											static_cast<ELFIO::Elf_Sxword>(typeinfo_base + data_offset));

			data_offset += 8;  // Each typeinfo pointer is 8 bytes
		}
	}

	if (g_enable_debug_output) {
		std::cerr << "Generated .gcc_except_table section with "
				  << function_lsda_map_.size() << " LSDAs ("
				  << gcc_except_table_data.size() << " bytes), "
				  << all_type_table_relocations.size() << " type_info relocations" << std::endl;
	}
}

// Section pointers for quick access

// Symbol table accessor

// String table accessor for symbol names

// Relocation accessors (one per section that needs relocations)

// Cache for section name → section pointer lookups (avoids O(n) iteration)

// String literal counter for generating unique names

// Function signatures for name mangling

// Track functions that already have exception info to avoid duplicates (O(1) lookup)

// Cache for symbol name → symbol index lookups (avoids O(n) iteration per lookup).
// Uses transparent hashing so std::string_view lookups avoid temporary std::string allocation.

// ===== DWARF4 debug info data =====

/**
 * @brief Create standard ELF sections
 */
void ElfFileWriter::createStandardSections() {
	// .text - executable code
	text_section_ = elf_writer_.sections.add(".text");
	text_section_->set_type(ELFIO::SHT_PROGBITS);
	text_section_->set_flags(ELFIO::SHF_ALLOC | ELFIO::SHF_EXECINSTR);
	text_section_->set_addr_align(16);

	// .data - initialized data
	data_section_ = elf_writer_.sections.add(".data");
	data_section_->set_type(ELFIO::SHT_PROGBITS);
	data_section_->set_flags(ELFIO::SHF_ALLOC | ELFIO::SHF_WRITE);
	data_section_->set_addr_align(8);

	// .bss - uninitialized data
	bss_section_ = elf_writer_.sections.add(".bss");
	bss_section_->set_type(ELFIO::SHT_NOBITS);
	bss_section_->set_flags(ELFIO::SHF_ALLOC | ELFIO::SHF_WRITE);
	bss_section_->set_addr_align(8);

	// .rodata - read-only data (constants, strings)
	rodata_section_ = elf_writer_.sections.add(".rodata");
	rodata_section_->set_type(ELFIO::SHT_PROGBITS);
	rodata_section_->set_flags(ELFIO::SHF_ALLOC);
	rodata_section_->set_addr_align(16);

	// .symtab - symbol table
	symtab_section_ = elf_writer_.sections.add(".symtab");
	symtab_section_->set_type(ELFIO::SHT_SYMTAB);
	symtab_section_->set_addr_align(8);
	symtab_section_->set_entry_size(elf_writer_.get_default_entry_size(ELFIO::SHT_SYMTAB));

	// .strtab - string table
	strtab_section_ = elf_writer_.sections.add(".strtab");
	strtab_section_->set_type(ELFIO::SHT_STRTAB);
	strtab_section_->set_addr_align(1);

	// Link symtab to strtab
	symtab_section_->set_link(strtab_section_->get_index());

	// Create symbol accessor
	symbol_accessor_ = std::make_unique<ELFIO::symbol_section_accessor>(
		elf_writer_, symtab_section_);

	// Create string accessor for symbol names
	string_accessor_ = std::make_unique<ELFIO::string_section_accessor>(strtab_section_);

	// Section symbols must be STB_LOCAL. Named STB_WEAK ".gcc_except_table"
	// / ".data" symbols merge across TUs, so one object's FDEs point at
	// another object's LSDA and __cxa_throw calls terminate (signal 6).
	addLocalSectionSymbol(*text_section_);
	addLocalSectionSymbol(*data_section_);
	addLocalSectionSymbol(*bss_section_);
	addLocalSectionSymbol(*rodata_section_);

	// .rela.text - relocations for .text section
	rela_text_section_ = elf_writer_.sections.add(".rela.text");
	rela_text_section_->set_type(ELFIO::SHT_RELA);
	rela_text_section_->set_info(text_section_->get_index());
	rela_text_section_->set_link(symtab_section_->get_index());
	rela_text_section_->set_addr_align(8);
	rela_text_section_->set_entry_size(elf_writer_.get_default_entry_size(ELFIO::SHT_RELA));

	// Create relocation accessor for .text
	rela_accessors_[".rela.text"] = std::make_unique<ELFIO::relocation_section_accessor>(
		elf_writer_, rela_text_section_);

	// .note.GNU-stack - marks stack as non-executable (security feature)
	// This section is empty but must be present to avoid linker warnings
	ELFIO::section* gnu_stack_section = elf_writer_.sections.add(".note.GNU-stack");
	gnu_stack_section->set_type(ELFIO::SHT_PROGBITS);
	gnu_stack_section->set_flags(0);	 // No flags = non-executable stack
	gnu_stack_section->set_addr_align(1);
	gnu_stack_section->set_size(0);	// Empty section

	if (g_enable_debug_output) {
		std::cerr << "Created standard ELF sections" << std::endl;
	}
}

ELFIO::Elf_Word ElfFileWriter::addLocalSectionSymbol(ELFIO::section& section) {
	auto* accessor_ptr = getSymbolAccessor();
	if (!accessor_ptr || !string_accessor_) {
		throw std::runtime_error("Symbol table is not initialized");
	}
	ELFIO::symbol_section_accessor& accessor = *accessor_ptr;
	const std::string& name = section.get_name();
	const ELFIO::Elf_Word existing = lookupSymbolIndex(name);
	if (existing != 0) {
		return existing;
	}
	// Parameters: (pStrWriter, name, value, size, bind, type, other, shndx)
	const ELFIO::Elf_Word idx = accessor.add_symbol(*string_accessor_, name.c_str(),
		0, 0, ELFIO::STB_LOCAL, ELFIO::STT_SECTION, ELFIO::STV_DEFAULT, section.get_index());
	// Keep cache in sync so generate_eh_frame() can find this symbol without a full rebuild
	symbol_index_cache_[name] = idx;
	return idx;
}

void ElfFileWriter::arrangeLocalSymbols() {
	auto* accessor_ptr = getSymbolAccessor();
	if (!accessor_ptr) {
		return;
	}
	ELFIO::symbol_section_accessor& accessor = *accessor_ptr;
	accessor.arrange_local_symbols([this](ELFIO::Elf_Xword first, ELFIO::Elf_Xword second) {
		for (auto& sec : elf_writer_.sections) {
			const ELFIO::Elf_Word type = sec->get_type();
			if (type != ELFIO::SHT_RELA && type != ELFIO::SHT_REL) {
				continue;
			}
			ELFIO::relocation_section_accessor rela(elf_writer_, sec.get());
			rela.swap_symbols(first, second);
		}
	});
	symbol_index_cache_.clear();
	symbol_index_cache_dirty_ = true;
}

/**
 * @brief Get section by name (cached for O(1) repeated lookups)
 */
ELFIO::section* ElfFileWriter::getSectionByName(const std::string& name) {
	auto it = section_name_cache_.find(name);
	if (it != section_name_cache_.end()) {
		return it->second;
	}
	for (auto& sec : elf_writer_.sections) {
		if (sec->get_name() == name) {
			section_name_cache_[name] = sec.get();
			return sec.get();
		}
	}
	return nullptr;
}

/**
 * @brief Get section for a given SectionType
 */
ELFIO::section* ElfFileWriter::getSectionForType(SectionType type) {
	// Map SectionType enum to ELF sections
	switch (type) {
	case SectionType::TEXT:
		return text_section_;
	case SectionType::DATA:
		return data_section_;
	case SectionType::BSS:
		return bss_section_;
	case SectionType::RDATA:
		return rodata_section_;
	default:
		return nullptr;
	}
}

/**
 * @brief Get symbol accessor
 */
ELFIO::symbol_section_accessor* ElfFileWriter::getSymbolAccessor() {
	return symbol_accessor_.get();
}

/**
 * @brief Get or create relocation section for a data section
 */
ELFIO::section* ElfFileWriter::getOrCreateRelocationSection(const std::string& section_name) {
	std::string rela_name = ".rela" + section_name;

	// Check if it already exists
	auto* existing = getSectionByName(rela_name);
	if (existing) {
		return existing;
	}

	// Get the target section
	auto* target_section = getSectionByName(section_name);
	if (!target_section) {
		throw std::runtime_error("Target section " + section_name + " not found");
	}

	// Create new relocation section
	auto* rela_section = elf_writer_.sections.add(rela_name);
	rela_section->set_type(ELFIO::SHT_RELA);
	rela_section->set_info(target_section->get_index());
	rela_section->set_link(symtab_section_->get_index());
	rela_section->set_addr_align(8);
	rela_section->set_entry_size(elf_writer_.get_default_entry_size(ELFIO::SHT_RELA));

	// Create relocation accessor
	rela_accessors_[rela_name] = std::make_unique<ELFIO::relocation_section_accessor>(
		elf_writer_, rela_section);

	if (g_enable_debug_output) {
		std::cerr << "Created relocation section " << rela_name << std::endl;
	}

	return rela_section;
}

/**
 * @brief Get relocation accessor for a section
 */
ELFIO::relocation_section_accessor* ElfFileWriter::getRelocationAccessor(const std::string& rela_section_name) {
	auto it = rela_accessors_.find(rela_section_name);
	if (it != rela_accessors_.end()) {
		return it->second.get();
	}
	return nullptr;
}

/**
 * @brief Get or create a symbol in the symbol table
 * @return Symbol index
 */
ELFIO::Elf_Word ElfFileWriter::getOrCreateSymbol(std::string_view name, unsigned char type, unsigned char bind,
												 ELFIO::Elf_Half section_index,
												 ELFIO::Elf64_Addr value, ELFIO::Elf_Xword size) {
	if (NameMangling::isTranslationUnitLocalMangledName(name)) {
		bind = ELFIO::STB_LOCAL;
	}
	// Check cache first (O(1)).
	// Invariant: every symbol added to ELFIO is also added to symbol_index_cache_,
	// so a cache miss means the symbol truly does not yet exist.
	auto cache_it = symbol_index_cache_.find(name);	// transparent: no temporary std::string
	if (cache_it != symbol_index_cache_.end()) {
		ELFIO::Elf_Word i = cache_it->second;
		// If existing symbol is undefined and we're providing a definition, update it
		auto* accessor = getSymbolAccessor();
		std::string sym_name;
		ELFIO::Elf64_Addr sym_value;
		ELFIO::Elf_Xword sym_size;
		unsigned char sym_bind, sym_type, sym_other;
		ELFIO::Elf_Half sym_section;
		accessor->get_symbol(i, sym_name, sym_value, sym_size, sym_bind, sym_type, sym_section, sym_other);
		if (sym_section == ELFIO::SHN_UNDEF && section_index != ELFIO::SHN_UNDEF) {
			ELFIO::section* symtab_sec = getSectionByName(".symtab");
			if (symtab_sec) {
				size_t entry_size = symtab_sec->get_entry_size();
				size_t offset = i * entry_size;
				// ELFIO's get_data() is const-only; cast is safe as we own the mutable section data
				char* data = const_cast<char*>(symtab_sec->get_data());
				// Symbol table entry layout (64-bit):
				// 0:4=st_name, 4:1=st_info, 5:1=st_other, 6:2=st_shndx, 8:8=st_value, 16:8=st_size
				data[offset + 4] = (bind << 4) | (type & 0x0F);
				*reinterpret_cast<ELFIO::Elf_Half*>(&data[offset + 6]) = section_index;
				*reinterpret_cast<ELFIO::Elf64_Addr*>(&data[offset + 8]) = value;
				*reinterpret_cast<ELFIO::Elf_Xword*>(&data[offset + 16]) = size;
			}
		}
		return i;
	}

	// Cache miss → symbol doesn't exist; create it and add to cache
	auto* accessor = getSymbolAccessor();
	ELFIO::Elf_Word new_idx = accessor->add_symbol(*string_accessor_, name.data(), value, size, bind, type, ELFIO::STV_DEFAULT, section_index);
	symbol_index_cache_.emplace(name, new_idx);	// name is std::string_view, emplace constructs std::string key
	return new_idx;
}

/**
 * @brief Get symbol count
 */
size_t ElfFileWriter::getSymbolCount() const {
	if (!symbol_accessor_)
		return 0;
	return symbol_accessor_->get_symbols_num();
}

/**
 * @brief Process string literal (remove quotes, handle escapes)
 */
std::string ElfFileWriter::processStringLiteral(std::string_view str_content) {
	std::string result;

	const auto parsed_literal = FlashCpp::parseStringLiteralToken(str_content);
	if (parsed_literal.is_raw) {
		if (parsed_literal.has_delimited_content) {
			result.append(parsed_literal.content);
		} else {
			result = std::string(parsed_literal.normalized_token);
		}
	} else if (parsed_literal.has_delimited_content) {
		// Remove quotes
		std::string_view content = parsed_literal.content;

		// Process escape sequences
		for (size_t i = 0; i < content.size(); ++i) {
			if (content[i] == '\\' && i + 1 < content.size()) {
				switch (content[i + 1]) {
				case 'n':
					result += '\n';
					++i;
					break;
				case 't':
					result += '\t';
					++i;
					break;
				case 'r':
					result += '\r';
					++i;
					break;
				case '\\':
					result += '\\';
					++i;
					break;
				case '"':
					result += '"';
					++i;
					break;
				case '0':
					result += '\0';
					++i;
					break;
				default:
					result += content[i];
					break;
				}
			} else {
				result += content[i];
			}
		}
	} else {
		result = std::string(str_content);
	}

	// Add null terminator
	result += '\0';
	return result;
}

/**
 * @brief Finalize sections before writing
 */
void ElfFileWriter::finalizeSections() {
	// Generate exception handling tables if needed
	// Generate .gcc_except_table first so LSDA offsets are known
	generate_gcc_except_table();
	// Then generate .eh_frame with LSDA pointers
	generate_eh_frame();
	// .gcc_except_table's local section symbol is added after function
	// globals; bubble locals to the front and retarget relocations.
	arrangeLocalSymbols();

	// Update section sizes and offsets
	// ELFIO handles most of this automatically, but we need to set sh_info for .symtab

	// For .symtab, sh_info should point to the first non-local symbol
	// Count all local symbols
	auto* accessor = getSymbolAccessor();
	if (accessor) {
		ELFIO::Elf_Xword sym_count = accessor->get_symbols_num();
		ELFIO::Elf_Xword first_global = sym_count;  // Default to end if no globals

		for (ELFIO::Elf_Xword i = 0; i < sym_count; ++i) {
			std::string sym_name;
			ELFIO::Elf64_Addr sym_value;
			ELFIO::Elf_Xword sym_size;
			unsigned char sym_bind, sym_type;
			ELFIO::Elf_Half sym_section;
			unsigned char sym_other;

			accessor->get_symbol(i, sym_name, sym_value, sym_size, sym_bind, sym_type, sym_section, sym_other);

			// Check if this is a local symbol (bind == STB_LOCAL)
			if (sym_bind != ELFIO::STB_LOCAL) {
				first_global = i;
				break;
			}
		}

		// Set sh_info to index of first global symbol
		symtab_section_->set_info(first_global);

		if (g_enable_debug_output) {
			std::cerr << "Symbol table: " << sym_count << " total symbols, first global at index " << first_global << std::endl;
		}
	}

	if (g_enable_debug_output) {
		std::cerr << "Finalizing sections:" << std::endl;
		std::cerr << "  .text size: " << text_section_->get_size() << std::endl;
		std::cerr << "  .data size: " << data_section_->get_size() << std::endl;
		std::cerr << "  .bss size: " << bss_section_->get_size() << std::endl;
		std::cerr << "  .rodata size: " << rodata_section_->get_size() << std::endl;
	}
}

// ===== DWARF4 helper methods =====

// Build (or rebuild) the symbol name→index cache from the current symbol table.
// Called lazily before any bulk symbol lookup to amortise the O(n) scan to O(1) per lookup.
void ElfFileWriter::buildSymbolIndexCache() {
	if (!symbol_index_cache_dirty_)
		return;
	symbol_index_cache_.clear();
	auto* accessor = getSymbolAccessor();
	if (!accessor) {
		symbol_index_cache_dirty_ = false;
		return;
	}
	ELFIO::Elf_Xword count = accessor->get_symbols_num();
	symbol_index_cache_.reserve(count);
	for (ELFIO::Elf_Xword i = 0; i < count; ++i) {
		std::string sym_name;
		ELFIO::Elf64_Addr sv;
		ELFIO::Elf_Xword ss;
		unsigned char sb, st, so;
		ELFIO::Elf_Half sec;
		accessor->get_symbol(i, sym_name, sv, ss, sb, st, sec, so);
		symbol_index_cache_.emplace(std::move(sym_name), static_cast<ELFIO::Elf_Word>(i));
	}
	symbol_index_cache_dirty_ = false;
}

// Look up a symbol index by name using the cache.  Builds the cache on first use.
// Returns 0 (null symbol) if not found.
ELFIO::Elf_Word ElfFileWriter::lookupSymbolIndex(const std::string& name) {
	buildSymbolIndexCache();
	auto it = symbol_index_cache_.find(name);
	return it != symbol_index_cache_.end() ? it->second : 0;
}

// Update the st_size field of a FUNC symbol by name
void ElfFileWriter::updateSymbolSize(const std::string& name, uint32_t size) {
	auto* accessor = getSymbolAccessor();
	if (!accessor)
		return;
	buildSymbolIndexCache();
	auto it = symbol_index_cache_.find(name);
	if (it == symbol_index_cache_.end())
		return;
	ELFIO::Elf_Xword i = it->second;
	ELFIO::section* symtab_sec = getSectionByName(".symtab");
	if (!symtab_sec)
		return;
	// Verify it's a FUNC symbol before patching
	std::string sym_name;
	ELFIO::Elf64_Addr sym_value;
	ELFIO::Elf_Xword sym_size;
	unsigned char sym_bind, sym_type, sym_other;
	ELFIO::Elf_Half sym_section;
	accessor->get_symbol(i, sym_name, sym_value, sym_size, sym_bind, sym_type, sym_section, sym_other);
	if (sym_type != ELFIO::STT_FUNC)
		return;
	size_t entry_size = symtab_sec->get_entry_size();
	// ELFIO's get_data() is const-only; cast is safe as we own the mutable section data
	char* data = const_cast<char*>(symtab_sec->get_data());
	// st_size is at offset 16 in a 64-bit ELF symbol entry
	*reinterpret_cast<ELFIO::Elf_Xword*>(&data[i * entry_size + 16]) = size;
}

// Map CodeView x64 register code to DWARF x86-64 register number (System V AMD64)
int ElfFileWriter::dwarfRegFromCodeViewReg(uint16_t cv) {
	switch (cv) {
	case 0:
		return 0; // RAX
	case 1:
		return 2; // RCX
	case 2:
		return 1; // RDX
	case 3:
		return 3; // RBX
	case 4:
		return 7; // RSP
	case 5:
		return 6; // RBP
	case 6:
		return 4; // RSI
	case 7:
		return 5; // RDI
	case 8:
		return 8;
	case 9:
		return 9;
	case 10:
		return 10;
	case 11:
		return 11;
	case 12:
		return 12;
	case 13:
		return 13;
	case 14:
		return 14;
	case 15:
		return 15;
	default:
		if (cv >= 154 && cv <= 169)
			return 17 + (cv - 154); // XMM0-15
		return -1;
	}
}

// DWARF encoding helpers
void ElfFileWriter::dw_u8(std::vector<uint8_t>& b, uint8_t v) { b.push_back(v); }
void ElfFileWriter::dw_u16(std::vector<uint8_t>& b, uint16_t v) {
	b.push_back(v);
	b.push_back(v >> 8);
}
void ElfFileWriter::dw_u32(std::vector<uint8_t>& b, uint32_t v) {
	b.push_back(v);
	b.push_back(v >> 8);
	b.push_back(v >> 16);
	b.push_back(v >> 24);
}
void ElfFileWriter::dw_u64(std::vector<uint8_t>& b, uint64_t v) {
	for (int i = 0; i < 8; ++i) {
		b.push_back(v & 0xff);
		v >>= 8;
	}
}
void ElfFileWriter::dw_uleb(std::vector<uint8_t>& b, uint64_t v) {
	do {
		uint8_t byte = v & 0x7f;
		v >>= 7;
		if (v)
			byte |= 0x80;
		b.push_back(byte);
	} while (v);
}
void ElfFileWriter::dw_sleb(std::vector<uint8_t>& b, int64_t v) {
	bool more = true;
	while (more) {
		uint8_t byte = v & 0x7f;
		v >>= 7;
		if ((v == 0 && !(byte & 0x40)) || (v == -1 && (byte & 0x40)))
			more = false;
		else
			byte |= 0x80;
		b.push_back(byte);
	}
}
// Patch a previously reserved 4-byte field
void ElfFileWriter::dw_patch32(std::vector<uint8_t>& b, uint32_t off, uint32_t v) {
	b[off] = v;
	b[off + 1] = v >> 8;
	b[off + 2] = v >> 16;
	b[off + 3] = v >> 24;
}

// Build a DW_OP_fbreg location expression for a stack-relative variable.
// CFA = RBP + 16 (from .eh_frame), so a variable at [RBP + rbp_off] has
// frame-base offset rbp_off - 16.
std::vector<uint8_t> ElfFileWriter::dwarfFbregExpr(int32_t rbp_off) {
	std::vector<uint8_t> expr;
	expr.push_back(0x91); // DW_OP_fbreg
	dw_sleb(expr, static_cast<int64_t>(rbp_off) - 16);
	return expr;
}

// Build a DW_OP_reg<N> or DW_OP_regx location expression for a register variable.
std::vector<uint8_t> ElfFileWriter::dwarfRegExpr(int dwarf_reg) {
	std::vector<uint8_t> expr;
	if (dwarf_reg >= 0 && dwarf_reg <= 31) {
		expr.push_back(static_cast<uint8_t>(0x50 + dwarf_reg)); // DW_OP_reg0..DW_OP_reg31
	} else {
		expr.push_back(0x90); // DW_OP_regx
		dw_uleb(expr, static_cast<uint64_t>(dwarf_reg));
	}
	return expr;
}

// Create or look up a symbol index needed for DWARF relocations.
// Returns the existing symbol index if found, otherwise creates an undefined entry.
ELFIO::Elf_Word ElfFileWriter::dwarfSymbolIndex(const std::string& name) {
	buildSymbolIndexCache();
	auto it = symbol_index_cache_.find(name);
	if (it != symbol_index_cache_.end())
		return it->second;
	// Not found – add a placeholder (will be resolved at link time)
	auto* accessor = getSymbolAccessor();
	ELFIO::Elf_Word idx = accessor->add_symbol(*string_accessor_, name.c_str(), 0, 0,
											   ELFIO::STB_GLOBAL, ELFIO::STT_FUNC,
											   ELFIO::STV_DEFAULT, ELFIO::SHN_UNDEF);
	symbol_index_cache_[name] = idx;
	return idx;
}

// Generate all DWARF4 debug sections
void ElfFileWriter::generateDwarfSections() {
	const std::string src_file = !debug_source_files_.empty()
									 ? debug_source_files_[0]
									 : "unknown.cpp";

	// ── .debug_str ──────────────────────────────────────────────────────────
	std::vector<uint8_t> str_data;
	std::unordered_map<std::string, uint32_t> str_cache;

	auto addStr = [&](const std::string& s) -> uint32_t {
		auto it = str_cache.find(s);
		if (it != str_cache.end())
			return it->second;
		uint32_t off = static_cast<uint32_t>(str_data.size());
		str_data.insert(str_data.end(), s.begin(), s.end());
		str_data.push_back(0);
		str_cache[s] = off;
		return off;
	};

	uint32_t producer_off = addStr("FlashCpp");
	uint32_t compdir_off = addStr(".");
	uint32_t srcfile_off = addStr(src_file);
	for (const auto& f : debug_functions_) {
		addStr(f.name);
		for (const auto& v : f.vars)
			addStr(v.name);
	}

	// ── .debug_abbrev ───────────────────────────────────────────────────────
	std::vector<uint8_t> abbrev_data;

	// Abbrev 1: DW_TAG_compile_unit, has children
	dw_uleb(abbrev_data, 1);
	dw_uleb(abbrev_data, 0x11);
	dw_u8(abbrev_data, 1);
	dw_uleb(abbrev_data, 0x25);
	dw_uleb(abbrev_data, 0x0e); // producer, strp
	dw_uleb(abbrev_data, 0x13);
	dw_uleb(abbrev_data, 0x05); // language, data2
	dw_uleb(abbrev_data, 0x03);
	dw_uleb(abbrev_data, 0x0e); // name, strp
	dw_uleb(abbrev_data, 0x1b);
	dw_uleb(abbrev_data, 0x0e); // comp_dir, strp
	dw_uleb(abbrev_data, 0x10);
	dw_uleb(abbrev_data, 0x17); // stmt_list, sec_offset
	dw_u8(abbrev_data, 0);
	dw_u8(abbrev_data, 0);

	// Abbrev 2: DW_TAG_subprogram, has children
	dw_uleb(abbrev_data, 2);
	dw_uleb(abbrev_data, 0x2e);
	dw_u8(abbrev_data, 1);
	dw_uleb(abbrev_data, 0x3f);
	dw_uleb(abbrev_data, 0x19); // external, flag_present
	dw_uleb(abbrev_data, 0x03);
	dw_uleb(abbrev_data, 0x0e); // name, strp
	dw_uleb(abbrev_data, 0x11);
	dw_uleb(abbrev_data, 0x01); // low_pc, addr
	dw_uleb(abbrev_data, 0x12);
	dw_uleb(abbrev_data, 0x07); // high_pc, data8
	dw_uleb(abbrev_data, 0x40);
	dw_uleb(abbrev_data, 0x18); // frame_base, exprloc
	dw_u8(abbrev_data, 0);
	dw_u8(abbrev_data, 0);

	// Abbrev 3: DW_TAG_formal_parameter, no children
	dw_uleb(abbrev_data, 3);
	dw_uleb(abbrev_data, 0x05);
	dw_u8(abbrev_data, 0);
	dw_uleb(abbrev_data, 0x03);
	dw_uleb(abbrev_data, 0x0e); // name, strp
	dw_uleb(abbrev_data, 0x49);
	dw_uleb(abbrev_data, 0x13); // type, ref4
	dw_uleb(abbrev_data, 0x02);
	dw_uleb(abbrev_data, 0x18); // location, exprloc
	dw_u8(abbrev_data, 0);
	dw_u8(abbrev_data, 0);

	// Abbrev 4: DW_TAG_variable, no children
	dw_uleb(abbrev_data, 4);
	dw_uleb(abbrev_data, 0x34);
	dw_u8(abbrev_data, 0);
	dw_uleb(abbrev_data, 0x03);
	dw_uleb(abbrev_data, 0x0e); // name, strp
	dw_uleb(abbrev_data, 0x49);
	dw_uleb(abbrev_data, 0x13); // type, ref4
	dw_uleb(abbrev_data, 0x02);
	dw_uleb(abbrev_data, 0x18); // location, exprloc
	dw_u8(abbrev_data, 0);
	dw_u8(abbrev_data, 0);

	// Abbrev 5: DW_TAG_base_type, no children
	dw_uleb(abbrev_data, 5);
	dw_uleb(abbrev_data, 0x24);
	dw_u8(abbrev_data, 0);
	dw_uleb(abbrev_data, 0x03);
	dw_uleb(abbrev_data, 0x0e); // name, strp
	dw_uleb(abbrev_data, 0x3e);
	dw_uleb(abbrev_data, 0x0b); // encoding, data1
	dw_uleb(abbrev_data, 0x0b);
	dw_uleb(abbrev_data, 0x0b); // byte_size, data1
	dw_u8(abbrev_data, 0);
	dw_u8(abbrev_data, 0);

	dw_u8(abbrev_data, 0); // end of abbrev table

	// ── .debug_line ─────────────────────────────────────────────────────────
	std::vector<uint8_t> line_data;
	// (offset_in_line_data, function_symbol_name)
	std::vector<std::pair<uint32_t, std::string>> line_relocs;

	// Header (DWARF4 line number program header)
	uint32_t unit_len_off = static_cast<uint32_t>(line_data.size());
	dw_u32(line_data, 0);					  // unit_length placeholder
	dw_u16(line_data, 4);					  // version = 4
	uint32_t hdr_len_off = static_cast<uint32_t>(line_data.size());
	dw_u32(line_data, 0);					  // header_length placeholder
	uint32_t hdr_body_start = static_cast<uint32_t>(line_data.size());
	dw_u8(line_data, 1);					 // minimum_instruction_length
	dw_u8(line_data, 1);					 // maximum_ops_per_insn (DWARF4)
	dw_u8(line_data, 1);					 // default_is_stmt
	dw_u8(line_data, static_cast<uint8_t>(-5)); // line_base = -5
	dw_u8(line_data, 14);					  // line_range
	dw_u8(line_data, 13);					  // opcode_base
	// standard_opcode_lengths[1..12]
	static constexpr uint8_t kOpcLens[12] = {0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1};
	for (uint8_t l : kOpcLens)
		dw_u8(line_data, l);
	dw_u8(line_data, 0);					 // include_directories: empty list
	// file_names: entry 1
	for (char c : src_file)
		dw_u8(line_data, static_cast<uint8_t>(c));
	dw_u8(line_data, 0);					 // name null terminator
	dw_uleb(line_data, 0);				   // directory index
	dw_uleb(line_data, 0);				   // mtime
	dw_uleb(line_data, 0);				   // file size
	dw_u8(line_data, 0);					 // end of file_names list

	// Patch header_length
	uint32_t hdr_len_val = static_cast<uint32_t>(line_data.size()) - hdr_body_start;
	dw_patch32(line_data, hdr_len_off, hdr_len_val);

	// Line number program – one sequence per function
	for (const auto& f : debug_functions_) {
		if (f.length == 0 || f.lines.empty())
			continue;

		// Sort line entries by code offset
		std::vector<DebugLineEntry> sorted_lines = f.lines;
		std::sort(sorted_lines.begin(), sorted_lines.end(),
				  [](const DebugLineEntry& a, const DebugLineEntry& b) {
					  return a.code_offset < b.code_offset;
				  });

		// DW_LNE_set_address at function start
		dw_u8(line_data, 0x00);				// extended opcode
		dw_uleb(line_data, 9);			   // length: 1 + 8
		dw_u8(line_data, 0x02);				// DW_LNE_set_address
		uint32_t addr_off = static_cast<uint32_t>(line_data.size());
		line_relocs.push_back({addr_off, f.name});
		dw_u64(line_data, 0);				  // address (filled by relocation)

		uint32_t cur_addr = 0;
		uint32_t cur_line = 1; // initial line register = 1

		for (const auto& le : sorted_lines) {
			// Advance PC
			if (le.code_offset > cur_addr) {
				dw_u8(line_data, 0x02);		// DW_LNS_advance_pc
				dw_uleb(line_data, le.code_offset - cur_addr);
				cur_addr = le.code_offset;
			}
			// Advance line
			int32_t ldelta = static_cast<int32_t>(le.line_number) - static_cast<int32_t>(cur_line);
			if (ldelta != 0) {
				dw_u8(line_data, 0x03);		// DW_LNS_advance_line
				dw_sleb(line_data, ldelta);
				cur_line = le.line_number;
			}
			dw_u8(line_data, 0x01);			// DW_LNS_copy
		}

		// Advance to end of function
		if (f.length > cur_addr) {
			dw_u8(line_data, 0x02);
			dw_uleb(line_data, f.length - cur_addr);
		}

		// DW_LNE_end_sequence
		dw_u8(line_data, 0x00);
		dw_uleb(line_data, 1);
		dw_u8(line_data, 0x01);
	}

	// Patch unit_length for .debug_line
	dw_patch32(line_data, unit_len_off,
			   static_cast<uint32_t>(line_data.size()) - unit_len_off - 4);

	// ── .debug_info ─────────────────────────────────────────────────────────
	std::vector<uint8_t> info_data;
	std::vector<std::pair<uint32_t, std::string>> info_relocs;

	// Map CodeView type index to DWARF base type properties.
	// CV type indices (e.g. 0x74 = T_INT4) come from IRConverter's variable/parameter
	// type_index assignments; DWARF encoding constants follow DWARF4 §7.8 (DW_ATE_*).
	struct DwarfBaseType {
		const char* name;
		uint8_t encoding;
		uint8_t byte_size;
	};
	static constexpr std::pair<uint32_t, DwarfBaseType> kBaseTypes[] = {
		{0x10, {"char", 6, 1}},	// T_CHAR      → DW_ATE_signed_char
		{0x30, {"bool", 2, 1}},	// T_BOOL08    → DW_ATE_boolean
		{0x40, {"float", 4, 4}},	 // T_REAL32    → DW_ATE_float
		{0x41, {"double", 4, 8}},  // T_REAL64    → DW_ATE_float
		{0x72, {"long long", 5, 8}},	 // T_INT8      → DW_ATE_signed
		{0x74, {"int", 5, 4}},  // T_INT4      → DW_ATE_signed
	};

	// Collect unique CV type indices used by variables/parameters
	std::unordered_map<uint32_t, uint32_t> type_to_die_offset; // cv_type -> CU-relative offset

	// Compilation unit header
	uint32_t info_ul_off = static_cast<uint32_t>(info_data.size());
	dw_u32(info_data, 0);		  // unit_length placeholder
	dw_u16(info_data, 4);		  // version = 4
	dw_u32(info_data, 0);		  // debug_abbrev_offset = 0
	dw_u8(info_data, 8);		 // address_size = 8

	// DW_TAG_compile_unit (abbrev 1)
	dw_uleb(info_data, 1);
	dw_u32(info_data, producer_off);	 // DW_AT_producer
	dw_u16(info_data, 0x0004);		   // DW_AT_language = DW_LANG_C_plus_plus
	dw_u32(info_data, srcfile_off);		// DW_AT_name
	dw_u32(info_data, compdir_off);		// DW_AT_comp_dir
	dw_u32(info_data, 0);				  // DW_AT_stmt_list = 0 (offset into .debug_line)

	// Emit DW_TAG_base_type DIEs for all types referenced by variables
	// Only emit types that are actually used
	auto collectNeededTypes = [&]() {
		for (const auto& f : debug_functions_)
			for (const auto& v : f.vars)
				type_to_die_offset.try_emplace(v.cv_type_index, 0); // placeholder
	};
	collectNeededTypes();

	for (auto& [cv_type, die_offset] : type_to_die_offset) {
		// Find the base type descriptor
		const DwarfBaseType* bt = nullptr;
		for (const auto& [cv, desc] : kBaseTypes)
			if (cv == cv_type) {
				bt = &desc;
				break;
			}
		if (!bt)
			continue; // skip unknown types

		// Record this DIE's CU-relative offset (from start of unit_length field)
		die_offset = static_cast<uint32_t>(info_data.size()) - info_ul_off;
		// Emit DW_TAG_base_type (abbrev 5)
		dw_uleb(info_data, 5);
		dw_u32(info_data, addStr(bt->name)); // DW_AT_name (strp) - may extend str_data
		dw_u8(info_data, bt->encoding);		// DW_AT_encoding
		dw_u8(info_data, bt->byte_size);	 // DW_AT_byte_size
	}

	// DW_TAG_subprogram entries
	for (const auto& f : debug_functions_) {
		dw_uleb(info_data, 2);		   // abbrev 2 (DW_TAG_subprogram)
		// DW_AT_external: flag_present → no data emitted
		dw_u32(info_data, str_cache[f.name]); // DW_AT_name (strp)
		// DW_AT_low_pc: 8-byte address with relocation
		uint32_t low_pc_off = static_cast<uint32_t>(info_data.size());
		info_relocs.push_back({low_pc_off, f.name});
		dw_u64(info_data, 0);			  // DW_AT_low_pc (placeholder)
		dw_u64(info_data, f.length);	 // DW_AT_high_pc (data8 = length)
		// DW_AT_frame_base: exprloc = DW_OP_call_frame_cfa (1 byte)
		dw_uleb(info_data, 1);
		dw_u8(info_data, 0x9c);			// DW_OP_call_frame_cfa

		// Variable / parameter DIEs
		for (const auto& v : f.vars) {
			dw_uleb(info_data, v.is_parameter ? 3u : 4u);
			dw_u32(info_data, str_cache[v.name]); // DW_AT_name (strp)
			// DW_AT_type (ref4): CU-relative offset of base type DIE
			auto type_it = type_to_die_offset.find(v.cv_type_index);
			uint32_t type_ref = (type_it != type_to_die_offset.end()) ? type_it->second : 0;
			dw_u32(info_data, type_ref); // DW_AT_type
			// DW_AT_location (exprloc)
			std::vector<uint8_t> loc_expr;
			if (v.is_register && v.dwarf_reg >= 0)
				loc_expr = dwarfRegExpr(v.dwarf_reg);
			else
				loc_expr = dwarfFbregExpr(v.stack_off);
			dw_uleb(info_data, loc_expr.size());
			info_data.insert(info_data.end(), loc_expr.begin(), loc_expr.end());
		}

		dw_u8(info_data, 0); // DW_TAG_null (end subprogram children)
	}

	dw_u8(info_data, 0); // DW_TAG_null (end compile_unit children)

	// Patch unit_length
	dw_patch32(info_data, info_ul_off,
			   static_cast<uint32_t>(info_data.size()) - info_ul_off - 4);

	// ── Create ELF sections ──────────────────────────────────────────────────

	auto* debug_str_sec = elf_writer_.sections.add(".debug_str");
	debug_str_sec->set_type(ELFIO::SHT_PROGBITS);
	debug_str_sec->set_flags(0);	 // No SHF_MERGE: linker would dedup suffixes and invalidate our offsets
	debug_str_sec->set_addr_align(1);
	debug_str_sec->set_data(reinterpret_cast<const char*>(str_data.data()), str_data.size());

	auto* debug_abbrev_sec = elf_writer_.sections.add(".debug_abbrev");
	debug_abbrev_sec->set_type(ELFIO::SHT_PROGBITS);
	debug_abbrev_sec->set_flags(0);
	debug_abbrev_sec->set_addr_align(1);
	debug_abbrev_sec->set_data(reinterpret_cast<const char*>(abbrev_data.data()), abbrev_data.size());

	auto* debug_line_sec = elf_writer_.sections.add(".debug_line");
	debug_line_sec->set_type(ELFIO::SHT_PROGBITS);
	debug_line_sec->set_flags(0);
	debug_line_sec->set_addr_align(1);
	debug_line_sec->set_data(reinterpret_cast<const char*>(line_data.data()), line_data.size());

	auto* debug_info_sec = elf_writer_.sections.add(".debug_info");
	debug_info_sec->set_type(ELFIO::SHT_PROGBITS);
	debug_info_sec->set_flags(0);
	debug_info_sec->set_addr_align(1);
	debug_info_sec->set_data(reinterpret_cast<const char*>(info_data.data()), info_data.size());

	// Relocations for .debug_info (DW_AT_low_pc of each subprogram)
	if (!info_relocs.empty()) {
		auto* rela_sec = elf_writer_.sections.add(".rela.debug_info");
		rela_sec->set_type(ELFIO::SHT_RELA);
		rela_sec->set_info(debug_info_sec->get_index());
		rela_sec->set_link(symtab_section_->get_index());
		rela_sec->set_addr_align(8);
		rela_sec->set_entry_size(elf_writer_.get_default_entry_size(ELFIO::SHT_RELA));
		ELFIO::relocation_section_accessor rela(elf_writer_, rela_sec);
		for (const auto& [off, sym_name] : info_relocs)
			rela.add_entry(off, dwarfSymbolIndex(sym_name), ELFIO::R_X86_64_64, 0);
	}

	// Relocations for .debug_line (DW_LNE_set_address per function)
	if (!line_relocs.empty()) {
		auto* rela_sec = elf_writer_.sections.add(".rela.debug_line");
		rela_sec->set_type(ELFIO::SHT_RELA);
		rela_sec->set_info(debug_line_sec->get_index());
		rela_sec->set_link(symtab_section_->get_index());
		rela_sec->set_addr_align(8);
		rela_sec->set_entry_size(elf_writer_.get_default_entry_size(ELFIO::SHT_RELA));
		ELFIO::relocation_section_accessor rela(elf_writer_, rela_sec);
		for (const auto& [off, sym_name] : line_relocs)
			rela.add_entry(off, dwarfSymbolIndex(sym_name), ELFIO::R_X86_64_64, 0);
	}
}
