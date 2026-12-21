// Compile the compiler implementation once for the FlashCpp native tests.
// Three translation units were previously split by UNITY_SHARD_* macros to
// bound object size; measured clean builds are faster with a single blob and
// /bigobj handles the larger COFF section count.
#define UNITY_BUILD
#define UNITY_SHARD_SUPPORT
#define UNITY_SHARD_PARSER_CORE
#define UNITY_SHARD_PARSER_TEMPLATES
#define UNITY_SHARD_BACKEND
#include "CompilerIncludes.h"
