#include "CompilerIncludes.h"
#include "CanonicalShapeTelemetry.h"
#include "ManglingTelemetry.h"
#include "SemanticFactsDump.h"

// Timing helper
struct PhaseTimer {
	std::chrono::high_resolution_clock::time_point start;
	const char* phase_name;
	bool print_enabled;
	double* accumulator = nullptr;
	FlashCpp::AllocationPhase allocation_phase = FlashCpp::AllocationPhase::Unknown;

	PhaseTimer(const char* name, bool print_enable, double* accum, FlashCpp::AllocationPhase alloc_phase)
		: start(std::chrono::high_resolution_clock::now()),
		  phase_name(name),
		  print_enabled(print_enable),
		  accumulator(accum),
		  allocation_phase(alloc_phase) {
		if (FlashCpp::AllocationTracker::isEnabled()) {
			FlashCpp::AllocationTracker::setPhase(allocation_phase);
		}
	}

	~PhaseTimer() {
		auto end = std::chrono::high_resolution_clock::now();
		auto duration = std::chrono::duration_cast<std::chrono::microseconds>(end - start);
		double ms = duration.count() / 1000.0;

		if (accumulator) {
			*accumulator += ms;
		}

		if (print_enabled) {
			FLASH_LOG(General, Info, "  ", phase_name, ": ", std::fixed, std::setprecision(3), ms, " ms\n");
		}
	}
};

// Helper function to print timing summary
void printTimingSummary(double preprocessing_time, double lexer_setup_time, double parsing_time,
						double semantic_analysis_time,
						double ir_conversion_time, double deferred_gen_time, double codegen_time,
						std::chrono::high_resolution_clock::time_point total_start) {
	auto total_end = std::chrono::high_resolution_clock::now();
	auto total_duration = std::chrono::duration_cast<std::chrono::microseconds>(total_end - total_start);
	double total_ms = total_duration.count() / 1000.0;

	FLASH_LOG(General, Info, "\n=== Compilation Timing ===");

	// Calculate sum of tracked phases and other (untracked) time
	double tracked_time = preprocessing_time + lexer_setup_time + parsing_time + semantic_analysis_time + ir_conversion_time + deferred_gen_time + codegen_time;
	double other_time = total_ms - tracked_time;
	if (other_time < 0)
		other_time = 0;	// Avoid negative due to timing imprecision

	// Calculate percentages
	double prep_pct = (preprocessing_time / total_ms) * 100.0;
	double lexer_pct = (lexer_setup_time / total_ms) * 100.0;
	double parse_pct = (parsing_time / total_ms) * 100.0;
	double sema_pct = (semantic_analysis_time / total_ms) * 100.0;
	double ir_pct = (ir_conversion_time / total_ms) * 100.0;
	double deferred_pct = (deferred_gen_time / total_ms) * 100.0;
	double code_pct = (codegen_time / total_ms) * 100.0;
	double other_pct = (other_time / total_ms) * 100.0;

	// Print table header
	FLASH_LOG(General, Info, "Phase            | Time (ms)  | Percentage");
	FLASH_LOG(General, Info, "-----------------|------------|-----------");

	// Print each phase
	FLASH_LOG(General, Info, "Preprocessing    | ", std::fixed, std::setprecision(3), std::setw(10), preprocessing_time, " | ", std::setw(9), prep_pct, "%");
	FLASH_LOG(General, Info, "Lexer Setup      | ", std::fixed, std::setprecision(3), std::setw(10), lexer_setup_time, " | ", std::setw(9), lexer_pct, "%");
	FLASH_LOG(General, Info, "Parsing          | ", std::fixed, std::setprecision(3), std::setw(10), parsing_time, " | ", std::setw(9), parse_pct, "%");
	FLASH_LOG(General, Info, "Semantic Analysis| ", std::fixed, std::setprecision(3), std::setw(10), semantic_analysis_time, " | ", std::setw(9), sema_pct, "%");
	FLASH_LOG(General, Info, "IR Conversion    | ", std::fixed, std::setprecision(3), std::setw(10), ir_conversion_time, " | ", std::setw(9), ir_pct, "%");
	FLASH_LOG(General, Info, "Deferred Gen     | ", std::fixed, std::setprecision(3), std::setw(10), deferred_gen_time, " | ", std::setw(9), deferred_pct, "%");
	FLASH_LOG(General, Info, "Code Generation  | ", std::fixed, std::setprecision(3), std::setw(10), codegen_time, " | ", std::setw(9), code_pct, "%");
	FLASH_LOG(General, Info, "Other            | ", std::fixed, std::setprecision(3), std::setw(10), other_time, " | ", std::setw(9), other_pct, "%");
	FLASH_LOG(General, Info, "-----------------|------------|-----------");
	FLASH_LOG(General, Info, "TOTAL            | ", std::fixed, std::setprecision(3), std::setw(10), total_ms, " | ", std::setw(9), 100.0, "%");
	FLASH_LOG(General, Info, "\n");
	FlashCpp::printManglingTelemetry();
}

// Forward declaration
int main_impl(int argc, char* argv[]);

enum class CompilerExitStatus : int {
	Success = 0,
	SourceRejected = 1,
	InternalFailure = 2,
};

// Renders every diagnostic accumulated in the engine during a rejected parse.
// Used by the rejection paths whose own message is legacy text (no structured
// diagnostic), so engine-reported records surface exactly once with their ID
// tags. The categorized log copy carries the [ERROR][Parser] prefix; the
// plain copy is the tool-readable line.
void printAccumulatedEngineDiagnostics(CompileContext& context, const Lexer& lexer) {
	for (const Diagnostic& diagnostic : context.diagnostics().diagnostics()) {
		std::string rendered_diagnostic = renderDiagnostic(
			diagnostic, context.diagnostics(), lexer.file_paths());
		FLASH_LOG(Parser, Error, rendered_diagnostic);
		std::cerr << rendered_diagnostic << std::endl;
	}
}

constexpr int exitCode(CompilerExitStatus status) {
	return static_cast<int>(status);
}

#if !defined(_WIN32)
#include <sys/resource.h>
#endif

// Linux/Unix default RLIMIT_STACK is often 8MB, which is too small for deep but
// finite class-template instantiation chains in -O0 debug builds. Raise the soft
// limit when permitted so Nest/Chain depth regressions match Windows' larger
// reserved stack without requiring callers to set ulimit.
// Measured worst case (tests/test_template_cache_hit_depth_ret0.cpp, Chain<39>):
// each base-class instantiation level recurses through three fat substitution
// frames (~130KB total at -O0), so a 39-deep chain needs ~17MB in the sharded
// build. 64MB leaves headroom for longer chains without committing pages that
// are never touched (the limit is soft; only faulted stack pages cost memory).
static void ensureMinimumProcessStackSize() {
#if !defined(_WIN32)
	constexpr rlim_t kMinimumStackBytes = static_cast<rlim_t>(64ull * 1024ull * 1024ull);
	rlimit limit{};
	if (getrlimit(RLIMIT_STACK, &limit) != 0) {
		return;
	}
	if (limit.rlim_cur == RLIM_INFINITY || limit.rlim_cur >= kMinimumStackBytes) {
		return;
	}

	rlim_t new_soft = kMinimumStackBytes;
	if (limit.rlim_max != RLIM_INFINITY && limit.rlim_max < new_soft) {
		new_soft = limit.rlim_max;
	}
	if (new_soft <= limit.rlim_cur) {
		return;
	}

	limit.rlim_cur = new_soft;
	(void)setrlimit(RLIMIT_STACK, &limit);
#endif
}

// Helper function to set mangling style in both CompileContext and NameMangling namespace
// Also sets the data model to match (MSVC -> LLP64, Itanium -> LP64)
// This automatic association assumes typical platform conventions:
//   MSVC mangling = Windows target = LLP64 (long is 32-bit)
//   Itanium mangling = Linux/Unix target = LP64 (long is 64-bit)
// For cross-compilation with different data models, a separate --data-model option
// could be added in the future to override this default behavior.
static void setManglingStyle(CompileContext& context, CompileContext::ManglingStyle style) {
	context.setManglingStyle(style);
	// Sync with NameMangling global (enum values match by design)
	NameMangling::g_mangling_style = static_cast<NameMangling::ManglingStyle>(static_cast<int>(style));

	// Set data model based on mangling style (see comment above for rationale)
	if (style == CompileContext::ManglingStyle::MSVC) {
		context.setDataModel(CompileContext::DataModel::LLP64);
		g_target_data_model = TargetDataModel::LLP64;
	} else {
		context.setDataModel(CompileContext::DataModel::LP64);
		g_target_data_model = TargetDataModel::LP64;
	}
}

// Boundary-0 migration telemetry: diagnostics still emitted outside the
// structured engine (legacy CompileError strings and ParseResult errors).
// Printed on every post-parse exit path so fixed-corpus baselines observe
// error terminations too, not only successful pipelines.
static void printOutsideDiagnosticTelemetry() {
	FLASH_LOG(General, Info, "\nDiagnostics emitted outside DiagnosticEngine: ",
			  diagnosticsEmittedOutsideEngineCount());
	printMigrationTelemetry();
	printCanonicalShapeImportHistogram();
	printCanonicalTypeTableEndOfCompileStats();
	if (FrontendContext* active = FrontendContext::active()) {
		if (gSymbolTable.persistentScopePublicationEnabled()) {
			const FrontendContext& publisher = requirePersistentScopePublicationContext(gSymbolTable);
			if (publisher.scopeRecordCount() != gSymbolTable.scopeCount() ||
				publisher.currentScopeId() != gSymbolTable.currentScopeId()) {
				throw InternalError("FrontendContext scope arena diverged from SymbolTable");
			}
		}
		active->printArenaTelemetry();
	}
}

int main(int argc, char* argv[]) {
	ensureMinimumProcessStackSize();

	// Install crash handler for automatic crash logging with stack traces.
	// Installation failure (e.g. sigaltstack/sigaction rejected by the
	// kernel) means a later crash - especially a stack overflow - may not
	// produce a crash report, so treat it as a fatal startup error instead of
	// continuing silently unprotected.
	if (!CrashHandler::install()) {
		std::cerr << "Fatal error: failed to install crash handler" << std::endl;
		return exitCode(CompilerExitStatus::InternalFailure);
	}

	try {
		return main_impl(argc, argv);
	} catch (const CompileError& e) {
		std::cerr << "error: " << e.what();
		if (const Diagnostic* structured_error = e.structuredDiagnostic()) {
			std::cerr << " [";
			std::cerr << diagnosticIdName(structured_error->id);
			std::cerr << '#';
			std::cerr << diagnosticIdNumber(structured_error->id);
			std::cerr << ']';
		}
		std::cerr << std::endl;
		return exitCode(CompilerExitStatus::SourceRejected);
	} catch (const std::bad_any_cast& e) {
		std::cerr << "Fatal error: std::bad_any_cast - " << e.what() << std::endl;
		std::cerr << "This indicates an internal compiler error where a std::any was cast to the wrong type." << std::endl;
		std::cerr << "This usually happens during IR conversion or template instantiation." << std::endl;
		return exitCode(CompilerExitStatus::InternalFailure);
	} catch (const std::exception& e) {
		std::cerr << "Fatal error: " << e.what() << std::endl;
		return exitCode(CompilerExitStatus::InternalFailure);
	} catch (...) {
		std::cerr << "Fatal error: Unknown exception caught" << std::endl;
		return exitCode(CompilerExitStatus::InternalFailure);
	}
}

int main_impl(int argc, char* argv[]) {
	auto total_start = std::chrono::high_resolution_clock::now();

	CompileContext context;
	FrontendContext frontend_context;
	CommandLineParser argsparser(argc, argv, context);

	// Use the constexpr lookup helpers from Log.h (single source of truth)
	auto parseLevel = [](std::string_view sv) { return FlashCpp::levelFromName(sv); };
	auto parseCategory = [](std::string_view sv) { return FlashCpp::categoryFromName(sv); };

	// Handle log level setting from command line
	if (argsparser.hasOption("log-level"_opt)) {
		if (std::string_view level_sv = FlashCpp::get_if<std::string_view>(argsparser.optionValue("log-level"_opt)); !level_sv.empty()) {
			size_t colon_pos = level_sv.find(':');
			if (colon_pos != std::string_view::npos) {
				// Category-specific: category:level
				std::string_view cat_sv = level_sv.substr(0, colon_pos);
				std::string_view lev_sv = level_sv.substr(colon_pos + 1);
				FlashCpp::LogCategory cat = parseCategory(cat_sv);
				FlashCpp::LogLevel level = parseLevel(lev_sv);
				// Check if category is enabled at compile time
				if ((static_cast<uint32_t>(cat) & FLASHCPP_LOG_CATEGORIES) != 0 || cat == FlashCpp::LogCategory::General) {
					FlashCpp::LogConfig::setLevel(cat, level);
					FLASH_LOG(General, Info, "Set log level for category ", cat_sv, " to ", lev_sv);
				} else {
					FLASH_LOG(General, Error, "Cannot set log level for category ", cat_sv, ": category disabled at compile time");
				}
			} else {
				// Global level
				FlashCpp::LogLevel level = parseLevel(level_sv);
				FlashCpp::LogConfig::setLevel(level);
				FLASH_LOG(General, Info, "Set global log level to ", level_sv);
			}
		}
	}

	if (argsparser.hasOption("h"_opt) || argsparser.hasOption("help"_opt)) {
		CommandLineParser::printHelp();
		return exitCode(CompilerExitStatus::Success);
	}

	if (argsparser.hasOption("o"_opt)) {
		if (std::string_view output_file = FlashCpp::get_if<std::string_view>(argsparser.optionValue("o"_opt)); !output_file.empty())
			context.setOutputFile(output_file);
	}

	context.setVerboseMode(argsparser.hasFlag("v"_opt) || argsparser.hasFlag("verbose"_opt));
	context.setPreprocessorOnlyMode(argsparser.hasFlag("E"_opt));
	context.setDisableAccessControl(argsparser.hasFlag("fno-access-control"_opt) || argsparser.hasFlag("no-access-control"_opt));

	// Check for -fno-exceptions flag
	if (argsparser.hasFlag("fno-exceptions"_opt)) {
		extern bool g_enable_exceptions;
		g_enable_exceptions = false;
		FLASH_LOG(General, Info, "Exception handling disabled by -fno-exceptions flag");
	}

	// Compiler mode - controls which compiler's builtin macros to use
	// Auto-detect based on platform, but allow override with -fgcc-compat or -fclang-compat
	// Enables compiler-specific builtin macros like __SIZE_TYPE__, __PTRDIFF_TYPE__, etc.
	if (argsparser.hasFlag("fgcc-compat"_opt) || argsparser.hasFlag("fclang-compat"_opt)) {
		context.setCompilerMode(CompileContext::CompilerMode::GCC);
		FLASH_LOG(General, Debug, "Using GCC/Clang compiler mode (forced by flag)"sv);
	} else {
		// Auto-detect based on host platform (matches mangling style detection)
#if defined(_WIN32) || defined(_WIN64)
		context.setCompilerMode(CompileContext::CompilerMode::MSVC);
		FLASH_LOG(General, Debug, "Auto-detected compiler mode: MSVC (Windows)"sv);
#else
		context.setCompilerMode(CompileContext::CompilerMode::GCC);
		FLASH_LOG(General, Debug, "Auto-detected compiler mode: GCC (Linux/Unix)"sv);
#endif
	}

	// Name mangling style - auto-detected by platform but can be overridden
	// for cross-compilation support
	if (argsparser.hasOption("fmangling"_opt)) {
		if (std::string_view mangling_str = FlashCpp::get_if<std::string_view>(argsparser.optionValue("fmangling"_opt)); !mangling_str.empty()) {
			FLASH_LOG(General, Info, "Using name mangling style: "sv, mangling_str);
			if (mangling_str == "msvc") {
				setManglingStyle(context, CompileContext::ManglingStyle::MSVC);
			} else if (mangling_str == "itanium"sv) {
				setManglingStyle(context, CompileContext::ManglingStyle::Itanium);
			} else {
				FLASH_LOG(General, Warning, "Unknown mangling style: "sv, mangling_str, " (use 'msvc' or 'itanium')"sv);
			}
		}
	} else {
		// Auto-detect based on platform if not specified
#if defined(_WIN32) || defined(_WIN64)
		setManglingStyle(context, CompileContext::ManglingStyle::MSVC);
		FLASH_LOG(General, Debug, "Auto-detected name mangling style: MSVC (Windows)"sv);
#else
		setManglingStyle(context, CompileContext::ManglingStyle::Itanium);
		FLASH_LOG(General, Debug, "Auto-detected name mangling style: Itanium (Linux/Unix)"sv);
#endif
	}

	bool show_debug = argsparser.hasFlag("d"_opt) || argsparser.hasFlag("debug"_opt);
	bool show_perf_stats = argsparser.hasFlag("perf-stats"_opt) || argsparser.hasFlag("stats"_opt);
	bool show_alloc_stats = argsparser.hasFlag("alloc-stats"_opt) || argsparser.hasFlag("mem-stats"_opt);
	bool show_timing = argsparser.hasFlag("time"_opt) || argsparser.hasFlag("timing"_opt) || show_perf_stats;
	bool dump_sema_facts = argsparser.hasFlag("dump-sema-facts"_opt);
	FlashCpp::AllocationTracker::setEnabled(show_alloc_stats);

	// Set global debug flag (also enabled by verbose mode)
	g_enable_debug_output = show_debug || context.isVerboseMode();

	// Process input file arguments here...
	const auto& inputFileArgs = argsparser.inputFileArgs();
	if (inputFileArgs.empty()) {
		FLASH_LOG(General, Error, "No input file specified\n");
		return exitCode(CompilerExitStatus::InternalFailure);
	}
	std::filesystem::path inputFilePath(inputFileArgs.front());
	inputFilePath = std::filesystem::absolute(inputFilePath);
	context.setInputFile(inputFilePath.string());
	frontend_context.setTranslationUnitSourcePath(context.getInputFile().value());
	{
		std::error_code input_status_error;
		const bool input_is_regular_file = std::filesystem::is_regular_file(inputFilePath, input_status_error);
		std::ifstream input_probe(inputFilePath, std::ios::binary);
		if (input_status_error || !input_is_regular_file || !input_probe) {
			FLASH_LOG(General, Error, "Cannot read input file: ", inputFilePath.string());
			return exitCode(CompilerExitStatus::InternalFailure);
		}
	}

	// If no output file was specified, generate default output filename
	if (context.getOutputFile().empty()) {
		std::filesystem::path outputPath = inputFilePath;
		outputPath.replace_extension(".obj");
		// Strip directory - output to current directory
		outputPath = outputPath.filename();
		context.setOutputFile(outputPath.string());
	}

	// Add the directory of the input source file as an implicit include directory
	std::filesystem::path inputDirPath = inputFilePath.parent_path();
	context.addIncludeDir(inputDirPath.string());

	// Add system include directories for standard library headers
#if !defined(_WIN32) && !defined(_WIN64)
	const char* system_include_dirs[] = {
		"/usr/include/c++/14",
		"/usr/include/c++/14/bits",	// For relative includes like unicode-data.h
		"/usr/include/x86_64-linux-gnu/c++/14",
		"/usr/include/x86_64-linux-gnu/c++/14/bits",	 // For relative includes
		"/usr/include/c++/13",
		"/usr/include/c++/13/bits",
		"/usr/include/x86_64-linux-gnu/c++/13",
		"/usr/include/x86_64-linux-gnu/c++/13/bits",
		"/usr/include/c++/12",
		"/usr/include/c++/12/bits",
		"/usr/include/x86_64-linux-gnu/c++/12",
		"/usr/include/x86_64-linux-gnu/c++/12/bits",
		"/usr/lib/llvm-18/lib/clang/18/include",	 // Clang builtin headers (stddef.h, etc.)
		"/usr/lib/llvm-17/lib/clang/17/include",
		"/usr/lib/llvm-16/lib/clang/16/include",
		"/usr/include/x86_64-linux-gnu",	 // For bits/wordsize.h and other arch-specific headers
		"/usr/include",
	};
	for (const char* dir : system_include_dirs) {
		if (std::filesystem::exists(dir)) {
			context.addIncludeDir(dir);
		}
	}
#else
	// On Windows, add MSVC STL and UCRT include directories
	// Discover MSVC toolset version dynamically
	{
		const std::filesystem::path msvc_base = "C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC";
		if (std::filesystem::exists(msvc_base)) {
			// Find the latest toolset version directory
			std::string latest_version;
			for (const auto& entry : std::filesystem::directory_iterator(msvc_base)) {
				if (entry.is_directory()) {
					std::string name = entry.path().filename().string();
					if (latest_version.empty() || name > latest_version) {
						latest_version = name;
					}
				}
			}
			if (!latest_version.empty()) {
				auto include_dir = msvc_base / latest_version / "include";
				if (std::filesystem::exists(include_dir)) {
					context.addIncludeDir(include_dir.string());
				}
			}
		}

		// Add UCRT include directory
		const std::filesystem::path winsdk_base = "C:/Program Files (x86)/Windows Kits/10/Include";
		if (std::filesystem::exists(winsdk_base)) {
			std::string latest_version;
			for (const auto& entry : std::filesystem::directory_iterator(winsdk_base)) {
				if (entry.is_directory()) {
					std::string name = entry.path().filename().string();
					if (latest_version.empty() || name > latest_version) {
						latest_version = name;
					}
				}
			}
			if (!latest_version.empty()) {
				auto ucrt_dir = winsdk_base / latest_version / "ucrt";
				if (std::filesystem::exists(ucrt_dir)) {
					context.addIncludeDir(ucrt_dir.string());
				}
				auto shared_dir = winsdk_base / latest_version / "shared";
				if (std::filesystem::exists(shared_dir)) {
					context.addIncludeDir(shared_dir.string());
				}
			}
		}
	}
#endif

	// Collect timing data silently
	double preprocessing_time = 0.0, lexer_setup_time = 0.0, parsing_time = 0.0, semantic_analysis_time = 0.0, ir_conversion_time = 0.0, deferred_gen_time = 0.0, codegen_time = 0.0;

	FileTree file_tree;
	FileReader file_reader(context, file_tree);
	{
		PhaseTimer timer("Preprocessing", false, &preprocessing_time, FlashCpp::AllocationPhase::Preprocessing);
		if (!file_reader.readFile(context.getInputFile().value())) {
			FLASH_LOG(General, Error, "Preprocessing rejected input file: ", context.getInputFile().value());
			const std::string message = "Preprocessing rejected input file: " + context.getInputFile().value();
			context.diagnostics().report(
				DiagnosticId::PreprocessingRejectedInput,
				DiagnosticSeverity::Error,
				SourceLocation(),
				message,
				{});
			std::cerr << "Error: " << message << " ["
					  << diagnosticIdName(DiagnosticId::PreprocessingRejectedInput)
					  << '#' << diagnosticIdNumber(DiagnosticId::PreprocessingRejectedInput)
					  << "]" << std::endl;
			return exitCode(CompilerExitStatus::SourceRejected);
		}
	}

	// Copy dependencies from FileTree to CompileContext for later use
	for (const auto& dep : file_tree.getAllDependencies()) {
		context.addDependency(dep);
	}

	// If preprocessor-only mode, we're done - the preprocessor already output the result
	if (context.isPreprocessorOnlyMode()) {
		return exitCode(CompilerExitStatus::Success);
	}

	FLASH_LOG(General, Debug, "Verbose mode = ", (context.isVerboseMode() ? "true" : "false"));
	if (context.isVerboseMode()) {
		// Use context and file_tree to perform the desired operation
		FLASH_LOG(General, Debug, "Output file: ", context.getOutputFile());
		FLASH_LOG(General, Debug, "Verbose mode: ", (context.isVerboseMode() ? "enabled" : "disabled"));
		FLASH_LOG(General, Debug, "Input file: ", context.getInputFile().value());
	}

	const std::string& preprocessed_source = file_reader.get_result();

	// Count source lines for operand storage reservation
	size_t source_line_count = std::count(preprocessed_source.begin(), preprocessed_source.end(), '\n');
	static constexpr size_t SAVED_TOKEN_SLOTS_PER_LINE = 20;
	static constexpr size_t SAVED_TOKEN_MAX_RESERVE = 256 * 1024;

	// Log preprocessing completion for progress tracking with lines/second
	double lines_per_sec = preprocessing_time > 0 ? (source_line_count * 1000.0 / preprocessing_time) : 0.0;
	printf("[Progress] Preprocessing complete: %zu lines in %.1f ms (%.0f lines/sec)\n",
		   source_line_count, preprocessing_time, lines_per_sec);
	fflush(stdout);

#ifdef USE_CHUNKED_OPERAND_STORAGE
	// Reserve space in global operand storage
	// Estimate: ~8 operands per source line (empirical heuristic)
	// This accounts for complex expressions, function calls, and temporary values
	size_t estimated_operands = source_line_count * 8;
	GlobalOperandStorage::instance().reserve(estimated_operands);

	if (show_perf_stats) {
		FLASH_LOG(General, Debug, "Source lines: ", source_line_count);
		FLASH_LOG(General, Debug, "Estimated operands: ", estimated_operands, " (8 per line)");
	}
#endif

	FlashCpp::resetManglingTelemetry();
	FLASH_LOG(General, Info, "===== FLASHCPP VERSION ", __DATE__, " ", __TIME__, " =====");
#if USE_OLD_STRING_APPROACH
	FLASH_LOG(General, Debug, "String approach: std::string (baseline)");
#else
	FLASH_LOG(General, Debug, "String approach: StackString<32> (optimized)");
#endif

	// Create lexer and parser, timing their construction
	// Lexer is allocated on heap so it can be constructed inside the timed block
	// but outlive it (since Parser stores a reference to it)
	std::unique_ptr<Lexer> lexer_ptr;
		std::unique_ptr<SemanticAnalysis> sema;
		std::unique_ptr<Parser> parser;
		TemplateEngine templateEngine;
		setTypeTableStatsEnabled(show_perf_stats);
	{
		PhaseTimer timer("Lexer Setup", false, &lexer_setup_time, FlashCpp::AllocationPhase::LexerSetup);
		lexer_ptr = std::make_unique<Lexer>(preprocessed_source, file_reader.get_line_map(), file_reader.get_file_paths());
		lexer_ptr->setMsvcSehKeywords(context.isMsvcMode());
		sema = std::make_unique<SemanticAnalysis>(context, gSymbolTable);
		// Allocate Parser on the heap to reduce stack usage - Parser has many large member variables
		parser = std::make_unique<Parser>(*lexer_ptr, context, *sema);
		parser->attachTemplateEngine(templateEngine);
		parser->setRuntimeStatsEnabled(show_perf_stats);
		// tests/std/README_STANDARD_HEADERS.md measured ~81,739 saved-token slots
		// for 4019 preprocessed <limits> lines (~20/line). Cap the heuristic so
		// unusually large translation units do not reserve excessive memory.
		parser->reserveSavedTokenStorage(std::min(source_line_count * SAVED_TOKEN_SLOTS_PER_LINE, SAVED_TOKEN_MAX_RESERVE));
	}
	Lexer& lexer = *lexer_ptr;
	ParseResult parse_result;
	bool parse_compile_error = false;
	std::string parse_compile_error_message;
	std::string parse_compile_error_notes;
	// When the thrown CompileError carries a structured diagnostic, this holds
	// the engine-rendered located text and takes precedence over message+notes.
	std::string parse_compile_error_structured_display;
	{
		PhaseTimer timer("Parsing", false, &parsing_time, FlashCpp::AllocationPhase::Parsing);
		// Note: Lexing happens lazily during parsing in this implementation
		// Template instantiation also happens during parsing

		try {
			parse_result = parser->parse();
		} catch (const CompileError& e) {
			// Phase 1 violations (e.g. non-dependent name not visible at template definition)
			// are thrown as CompileError from within template instantiation during parsing.
			parse_compile_error = true;
			parse_compile_error_message = e.what();
			if (e.structuredDiagnostic()) {
				// Engine-rendered output already includes the instantiation
				// context snapshot, so legacy unwinding notes are not appended.
				parse_compile_error_structured_display = e.renderStructuredDiagnostic(lexer.file_paths());
			}
			parse_compile_error_notes = g_parser_instantiation_notes;
			g_parser_instantiation_notes.clear();
		}
	}
	if (parse_compile_error || parse_result.is_error()) {
		if (show_perf_stats) {
			FlashCpp::printParsingPhaseBreakdown(parser.get(), parsing_time);
			parser->printRuntimeStats();
			printTypeTableStats();
			StackStringStats::print_stats();
			printOutsideDiagnosticTelemetry();
		}
		if (show_alloc_stats) {
			FlashCpp::AllocationTracker::printStats();
		}
		printTimingSummary(preprocessing_time, lexer_setup_time, parsing_time, semantic_analysis_time,
						   ir_conversion_time, deferred_gen_time, codegen_time, total_start);
		if (parse_compile_error) {
			if (!parse_compile_error_structured_display.empty()) {
				FLASH_LOG(Parser, Error, parse_compile_error_structured_display);
				std::cerr << parse_compile_error_structured_display << std::endl;
			} else {
				FLASH_LOG(Parser, Error, "error: ", parse_compile_error_message, parse_compile_error_notes);
				std::cerr << "error: " << parse_compile_error_message << parse_compile_error_notes << std::endl;
				printAccumulatedEngineDiagnostics(context, lexer);
			}
			return exitCode(CompilerExitStatus::SourceRejected);
		}
		// Print formatted error with file:line:column information and include stack
		recordDiagnosticEmittedOutsideEngine();
		std::string error_msg = parse_result.format_error(lexer.file_paths(), file_reader.get_line_map(), &lexer);
		FLASH_LOG(Parser, Error, error_msg);
		// Also print to stderr to ensure error is visible even with minimal logging
		std::cerr << error_msg << std::endl;
		// Diagnostics that were reported into the engine while the parser
		// recovered through its ParseResult channel render here once, at this
		// single rejection choke point.
		printAccumulatedEngineDiagnostics(context, lexer);
		return exitCode(CompilerExitStatus::SourceRejected);
	}

	const auto& ast = parser->get_nodes();
	FLASH_LOG(Parser, Debug, "After parsing, AST has ", ast.size(), " nodes\n");

	// Parser-side speculative type queries can hit the lazy member resolver while
	// enclosing classes are still incomplete. Clear the cache before codegen so
	// stale negative member lookups do not poison later IR generation.
	FlashCpp::gLazyMemberResolver.clearCache();

	// Semantic analysis pass (post-parse, pre-IR).
	// The object is kept alive past AstToIr construction so that AstToIr can
	// consume the semantic annotations (SemanticSlot side table, cast_info_table_).
	{
		PhaseTimer sema_timer("Semantic Analysis", false, &semantic_analysis_time,
							  FlashCpp::AllocationPhase::SemanticAnalysis);
		try {
			sema->run();
		} catch (const CompileError& e) {
			if (show_perf_stats) {
				printOutsideDiagnosticTelemetry();
			}
			if (e.structuredDiagnostic()) {
				std::string rendered_error = e.renderStructuredDiagnostic(lexer.file_paths());
				FLASH_LOG(General, Error, rendered_error);
				return exitCode(CompilerExitStatus::SourceRejected);
			}
			std::string notes = g_parser_instantiation_notes;
			g_parser_instantiation_notes.clear();
			FLASH_LOG(General, Error, "error: ", e.what(), notes);
			return exitCode(CompilerExitStatus::SourceRejected);
		} catch (const InternalError& e) {
			if (show_perf_stats) {
				printOutsideDiagnosticTelemetry();
			}
			FLASH_LOG(General, Error, "internal error: ", e.what());
			return exitCode(CompilerExitStatus::InternalFailure);
		}

		if (show_perf_stats) {
			const auto& stats = sema->stats();
			FLASH_LOG(General, Info, "Semantic analysis stats:");
			FLASH_LOG(General, Info, "  Total roots: ", stats.total_roots);
			FLASH_LOG(General, Info, "  Roots visited: ", stats.roots_visited);
			FLASH_LOG(General, Info, "  Expressions visited: ", stats.expressions_visited);
			FLASH_LOG(General, Info, "  Statements visited: ", stats.statements_visited);
			FLASH_LOG(General, Info, "  Canonical types interned: ", stats.canonical_types_interned);
			FLASH_LOG(General, Info, "  Unique canonical types: ", sema->typeContext().size());
			FLASH_LOG(General, Info, "  Slots filled: ", stats.slots_filled);
			FLASH_LOG(General, Info, "  Cast infos allocated: ", stats.cast_infos_allocated);
			FLASH_LOG(General, Info, "  Op calls resolved: ", stats.op_calls_resolved);
		}
		if (dump_sema_facts) {
			SemanticFactsDump::dumpPublishedFacts(frontend_context, *sema);
		}
	}

	if (!sema->hasPostParseNormalizationCompleted()) {
		throw InternalError("AstToIr requires completed post-parse semantic normalization");
	}
	AstToIr converter(gSymbolTable, context, *parser, *sema);

	// Reserve space for IR instructions
	// Estimate: ~2 instructions per source line (empirical heuristic)
	// This accounts for variable declarations, expressions, control flow, etc.
	size_t estimated_instructions = source_line_count * 2;
	converter.reserveInstructions(estimated_instructions);

	if (show_perf_stats) {
		FLASH_LOG(General, Info, "Estimated instructions: ", estimated_instructions, " (2 per line)");
	}

	if (show_debug) {
		FLASH_LOG(Codegen, Debug, "Visiting ", ast.size(), " AST nodes\n");
		for (size_t i = 0; i < ast.size(); ++i) {
			const auto& node = ast[i];
			FLASH_LOG(Codegen, Debug, "  Node ", i, ": type=", node.type_name());
			if (node.is<StructDeclarationNode>()) {
				FLASH_LOG(Codegen, Debug, " (struct: ", node.as<StructDeclarationNode>().name(), ")");
			} else if (node.is<FunctionDeclarationNode>()) {
				FLASH_LOG(Codegen, Debug, " (function: ", node.as<FunctionDeclarationNode>().decl_node().identifier_token().value(), ")");
			}
			FLASH_LOG(Codegen, Debug, "\n");
		}
	}

	// IR conversion (visiting AST nodes)
	size_t ir_conversion_error_count = 0;
	bool has_compile_errors = false;
	auto describeIrRootNode = [](const ASTNode& root) -> std::string {
		if (root.is<FunctionDeclarationNode>()) {
			return std::string(root.as<FunctionDeclarationNode>().decl_node().identifier_token().value());
		}
		return std::string(root.type_name());
	};
	{
		PhaseTimer ir_timer("IR Conversion", false, &ir_conversion_time, FlashCpp::AllocationPhase::IrConversion);
		// Re-evaluate ast.size() each iteration so appended template/member
		// instantiations are visited in the same pass. Constexpr materialization can
		// also insert a dependency at the front; after each visit, advance to the
		// node after the one we just processed by identity so a front insertion
		// cannot shift the cursor onto the same node again. Front-inserted
		// compile-time-only roots are intentionally not back-scanned: visiting
		// them can recursively materialize more roots and grow the worklist.
		for (size_t node_index = 0; node_index < ast.size(); ) {
			ASTNode node_handle = ast[node_index];
			const void* visited_node_key = node_handle.raw_pointer();
			if (show_debug && node_handle.is<FunctionDeclarationNode>()) {
				const auto& func = node_handle.as<FunctionDeclarationNode>();
				bool has_def = func.is_materialized();
				FLASH_LOG(Codegen, Debug, "Visiting FunctionDeclarationNode: ", func.decl_node().identifier_token().value(),
						  " has_definition=", has_def);
				if (has_def) {
					const BlockNode& def_block = func.get_definition().value().as<BlockNode>();
					FLASH_LOG(Codegen, Debug, "  -> Block has ", def_block.get_statements().size(), " statements");
				}
			}
			try {
				converter.visit(node_handle);
			} catch (const CompileError& e) {
				// Semantic errors (explicit ctor violations, etc.) - these are real compilation failures.
				// Exception: if the function still has unsubstituted placeholder (auto) parameter
				// types it was never meant to be code-generated; downgrade to a warning so that
				// valid user code is not incorrectly rejected.
				const std::string node_desc = describeIrRootNode(node_handle);
				bool has_unresolved_placeholder_signature = false;
				if (node_handle.is<FunctionDeclarationNode>()) {
					has_unresolved_placeholder_signature = functionHasUnresolvedPlaceholderSignature(node_handle.as<FunctionDeclarationNode>());
				}
				if (has_unresolved_placeholder_signature) {
					FLASH_LOG(Codegen, Warning, "IR error for function '", node_desc,
							  "' with unsubstituted placeholder signature types: ", e.what());
				} else {
					if (e.structuredDiagnostic()) {
						std::string rendered_error = e.renderStructuredDiagnostic(lexer.file_paths());
						FLASH_LOG(General, Error, rendered_error);
					} else {
						FLASH_LOG(General, Error, "Compile error in '", node_desc, "': ", e.what());
					}
					// Clear any stale parse-phase instantiation notes here without printing them.
					// These notes describe parse-time template context that is unrelated to this
					// codegen-phase error, so attaching them would be misleading.
					g_parser_instantiation_notes.clear();
					has_compile_errors = true;
				}
			} catch (const InternalError& e) {
				// An internal invariant fired while lowering this root. It must never be
				// reported as success: count it as a top-level IR-conversion failure so
				// the translation unit fails below.
				FLASH_LOG(General, Error, "IR conversion failed for node '",
						  describeIrRootNode(node_handle), "': ", e.what());
				++ir_conversion_error_count;
			} catch (const std::runtime_error& e) {
				FLASH_LOG(General, Error, "IR conversion failed for node '",
						  describeIrRootNode(node_handle), "': ", e.what());
				++ir_conversion_error_count;
			}
			if (has_compile_errors) {
				break;
			}

			// Advance past the node we just visited. Front inserts shift it right;
			// locate it by identity so we neither revisit it nor fall onto a
			// newly inserted compile-time-only root behind the cursor.
			size_t next_index = node_index + 1;
			if (visited_node_key != nullptr) {
				for (size_t search_index = node_index; search_index < ast.size(); ++search_index) {
					if (ast[search_index].raw_pointer() == visited_node_key) {
						next_index = search_index + 1;
						break;
					}
				}
			}
			node_index = next_index;
		}
	}

	// Deferred generation (lambdas and local struct member functions).
	// Failures here abort the TU — do not soft-skip missing member/lambda bodies.
	if (!has_compile_errors) {
		PhaseTimer deferred_timer("Deferred Gen", false, &deferred_gen_time, FlashCpp::AllocationPhase::DeferredGen);
		converter.generateCollectedLambdas();
		// Destructor bodies of in-class inline destructors wait for a destructor
		// call. Scan the IR generated so far before the first local-struct and
		// deferred-body passes so those bodies are emitted in the same drains.
		converter.requestOdrUsedDestructorBodies();
		converter.generateCollectedLocalStructMembers();

		// Generate remaining deferred member functions and ODR-used free inlines.
		// Emitting either queue can enqueue the other, so alternate until both drain.
		converter.queueOdrUsedSpecialMembers();
		while (true) {
			converter.requestOdrUsedDestructorBodies();
			if (converter.deferredMemberFunctionsPending() == 0 &&
				converter.deferredInlineFunctionsPending() == 0 &&
				converter.pendingTrivialDefaultConstructors() == 0 &&
				!converter.hasPendingOdrUsedSpecialMembers()) {
				break;
			}
			converter.generateDeferredMemberFunctions();
			converter.generateDeferredInlineFunctions();
			converter.generateTrivialDefaultConstructors();
			converter.queueOdrUsedSpecialMembers();
			// Deferred bodies can define function-local lambdas, which are collected
			// while their enclosing body is lowered and need their own emission pass.
			converter.generateCollectedLambdas();
		}
		converter.generateImplicitDestructors();
		// Synthesized destructors call member and base destructors, whose inline
		// bodies may still be waiting for that ODR-use.
		while (true) {
			converter.requestOdrUsedDestructorBodies();
			if (converter.deferredMemberFunctionsPending() == 0) {
				break;
			}
			converter.generateDeferredMemberFunctions();
		}

		// Note: Template instantiations happen during parsing, not here
	}

	const auto& ir = converter.getIr();

	if (FLASH_LOG_ENABLED(Codegen, Debug)) {
		FLASH_LOG(Codegen, Debug, "\n=== IR Instructions ===\n");
		const std::span<const IrInstruction> instructions = ir.getInstructions();
		size_t function_debug_name_index = 0;
		std::span<const StringHandle> local_debug_names;
		for (size_t instruction_index = 0; instruction_index < instructions.size(); ++instruction_index) {
			const IrInstruction& instruction = instructions[instruction_index];
			if (instruction.getOpcode() == IrOpcode::FunctionDecl) {
				local_debug_names = ir.localDebugNamesForFunction(function_debug_name_index);
				++function_debug_name_index;
			}
			FLASH_LOG(Codegen, Debug, instruction.getReadableString(local_debug_names));
		}
		FLASH_LOG(Codegen, Debug, "=== End IR ===\n\n");
	}

	if (ir_conversion_error_count > 0) {
		FLASH_LOG(General, Error, "Compilation failed during IR generation (",
				  ir_conversion_error_count, " top-level failures)");
		if (show_perf_stats) {
			printOutsideDiagnosticTelemetry();
		}
		return exitCode(CompilerExitStatus::InternalFailure);
	}

	// Semantic compile errors (explicit constructor violations, etc.) are fatal
	if (has_compile_errors) {
		FLASH_LOG(General, Error, "Compilation failed due to semantic errors");
		if (show_perf_stats) {
			printOutsideDiagnosticTelemetry();
		}
		return exitCode(CompilerExitStatus::SourceRejected);
	}

	// Platform detection: Use ELF on Linux/Unix, COFF on Windows
	// This can be overridden with command-line flags in the future
	bool useElfFormat = false;
#if defined(__linux__) || defined(__unix__) || defined(__APPLE__)
	useElfFormat = true;
#elif defined(_WIN32) || defined(_WIN64)
	useElfFormat = false;
#endif

	try {
		PhaseTimer timer("Code Generation", false, &codegen_time, FlashCpp::AllocationPhase::CodeGeneration);

		if (useElfFormat) {
#if defined(__linux__) || defined(__unix__) || defined(__APPLE__)
			// Use ELF format (Linux/Unix)
			FLASH_LOG(Codegen, Info, "Generating ELF object file (Linux/Unix target)");
			IrToObjConverter<ElfFileWriter> irConverter;
			irConverter.convert(ir, context.getOutputFile(), context.getInputFile().value(), show_timing);
#else
			FLASH_LOG(Codegen, Debug, "Generating ELF object file (Linux/Unix target) not supported on this platform yet");
#endif
		} else {
			// Use COFF format (Windows)
			FLASH_LOG(Codegen, Info, "Generating COFF object file (Windows target)");
			IrToObjConverter<ObjectFileWriter> irConverter;
			irConverter.convert(ir, context.getOutputFile(), context.getInputFile().value(), show_timing);
		}
	} catch (const std::bad_any_cast& e) {
		FLASH_LOG(General, Error, "Code generation failed with std::bad_any_cast: ", e.what());
		FLASH_LOG(General, Error, "This indicates an IR instruction has an unexpected payload type.");
		printTimingSummary(preprocessing_time, lexer_setup_time, parsing_time, semantic_analysis_time, ir_conversion_time, deferred_gen_time, codegen_time, total_start);
		if (show_perf_stats) {
			StackStringStats::print_stats();
			printOutsideDiagnosticTelemetry();
		}
		return exitCode(CompilerExitStatus::InternalFailure);
	} catch (const std::exception& e) {
		FLASH_LOG(General, Error, "Code generation failed: ", e.what());
		printTimingSummary(preprocessing_time, lexer_setup_time, parsing_time, semantic_analysis_time, ir_conversion_time, deferred_gen_time, codegen_time, total_start);
		if (show_perf_stats) {
			StackStringStats::print_stats();
			printOutsideDiagnosticTelemetry();
		}
		return exitCode(CompilerExitStatus::InternalFailure);
	} catch (...) {
		FLASH_LOG(General, Error, "Code generation failed with unknown exception");
		printTimingSummary(preprocessing_time, lexer_setup_time, parsing_time, semantic_analysis_time, ir_conversion_time, deferred_gen_time, codegen_time, total_start);
		if (show_perf_stats) {
			StackStringStats::print_stats();
			printOutsideDiagnosticTelemetry();
		}
		return exitCode(CompilerExitStatus::InternalFailure);
	}

	// Successful compilation still reports structured advisory diagnostics.
	for (const Diagnostic& diagnostic : context.diagnostics().diagnostics()) {
		if (diagnostic.severity == DiagnosticSeverity::Warning) {
			std::cerr << renderDiagnostic(diagnostic, context.diagnostics(), lexer.file_paths()) << std::endl;
		}
	}

	// Print final timing summary
	printTimingSummary(preprocessing_time, lexer_setup_time, parsing_time, semantic_analysis_time, ir_conversion_time, deferred_gen_time, codegen_time, total_start);

	// Show additional details if --time flag is used
	if (show_timing) {
		FLASH_LOG(General, Info, "Phase Details:");
		FLASH_LOG(General, Info, "  Lexer Setup: lexer and parser object construction");
		FLASH_LOG(General, Info, "  Parsing: lexing, parsing, and template instantiation");
		FLASH_LOG(General, Info, "  Semantic Analysis: post-parse semantic normalization");
		FLASH_LOG(General, Info, "  IR Conversion: AST to IR translation");
		FLASH_LOG(General, Info, "  Deferred Gen: lambda and local struct member function generation");
		FLASH_LOG(General, Info, "  Other: setup, teardown, and miscellaneous operations");

#if ENABLE_TEMPLATE_PROFILING
		TemplateProfilingStats::getInstance().printStats();
#endif
	}

	if (show_perf_stats) {
		FlashCpp::printParsingPhaseBreakdown(parser.get(), parsing_time);
		parser->printRuntimeStats();
		StackStringStats::print_stats();
		printTypeTableStats();

#ifdef USE_GLOBAL_OPERAND_STORAGE
		FLASH_LOG(General, Info, "\n");
		GlobalOperandStorage::instance().printStats();
#else
		FLASH_LOG(General, Info, "\nNote: Chunked operand storage is disabled. Enable USE_GLOBAL_OPERAND_STORAGE to see operand stats.\n\n");
#endif

		ir.printStats();

		// Boundary-0 migration telemetry: diagnostics still emitted outside the
		// structured engine (legacy CompileError strings and ParseResult errors).
		printOutsideDiagnosticTelemetry();
	}
	if (show_alloc_stats) {
		FlashCpp::AllocationTracker::printStats();
	}

	return exitCode(CompilerExitStatus::Success);
}
