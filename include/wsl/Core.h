#pragma once

#include "llvm/Support/Error.h"

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace wsl {

using FileId = std::uint32_t;
using StorageId = std::uint32_t;
using StorageSet = std::vector<StorageId>;
using DeclId = std::uint32_t;

struct StoragePath {
    DeclId root;
    bool thisObject;
    // Member declaration IDs and constant subscripts occupy distinct domains.
    std::vector<std::variant<DeclId, std::int64_t>> components;
};

enum class Status { Success, Violations, Configuration, Context, Parse, Safety, IO, ABI };

class Failure final : public llvm::ErrorInfo<Failure> {
  public:
    static char ID;
    Failure(Status status, std::string file, std::size_t offset, std::string reason);
    void log(llvm::raw_ostream &out) const override;
    std::error_code convertToErrorCode() const override;
    Status status;
    std::string file;
    std::size_t offset;
    std::string reason;
};

struct Extent {
    std::size_t begin = 0;
    std::size_t end = 0;
    auto operator<=>(const Extent &) const = default;
};

enum class Kind {
    Initialized,
    Uninitialized,
    Type,
    Assignment,
    Increment,
    Expression,
    If,
    Loop,
    Switch,
    Compound,
    Try,
    Return,
    Branch,
    Throw,
    Label,
    Fallthrough,
    Empty,
    Unknown,
    Coroutine,
    CoReturn
};

enum class Rule {
    LeadingWhitespace,
    TrailingWhitespace,
    ExcessWhitespace,
    Assignment,
    Declaration,
    Expression,
    If,
    Loop,
    Switch,
    Return,
    Branch,
    Label,
    ErrorCheck,
    RAII,
    Coroutine,
    Exception,
    CuddleLimit,
    Case,
    AfterBlock,
    AfterExpression,
    AssignmentExclusive,
    CuddleGroup,
    Count
};

enum class AssignmentMode { Compatible, Related, Exclusive };
enum class CompareOperator { eq, ne, lt, le, gt, ge };

struct ErrorPattern {
    std::optional<std::string> acquisitionFunction;
    std::optional<std::string> resultType;
    std::optional<std::string> predicateMethod;
    std::optional<CompareOperator> compareOperator;
    std::optional<std::int64_t> compareInteger;
};

struct ResourcePattern {
    std::string resourceType;
    std::optional<std::string> operationFunction;
    std::optional<std::string> operationMethod;
    std::optional<unsigned> argumentIndex;
};

struct Config {
    Config();

    bool enabled(Rule rule) const {
        return rules[static_cast<std::size_t>(rule)];
    }

    std::array<bool, static_cast<std::size_t>(Rule::Count)> rules{};
    unsigned maxEmptyLines = 1;
    unsigned branchMaxLines = 2;
    unsigned caseMaxLines = 0;
    unsigned cuddleMaxStatements = 1;
    bool allowFirstInBlock = true;
    bool allowWholeBlock = false;
    AssignmentMode assignmentMode = AssignmentMode::Compatible;
    std::vector<std::string> resultTypes{"::std::expected", "::std::optional", "::std::error_code",
                                         "::std::unique_ptr", "::std::shared_ptr"};
    std::vector<ErrorPattern> errorPatterns;
    std::vector<std::string> resourceTypes{"::std::lock_guard", "::std::unique_lock",
                                           "::std::shared_lock", "::std::scoped_lock"};
    std::vector<ResourcePattern> resourcePatterns;
    bool protectLineSensitiveCode = true;
    std::vector<std::string> lineSensitiveAPIs;
    bool includeHeaders = false;
    bool includeGenerated = false;
    bool reportSkippedRegions = false;
    bool expandRanges = false;
    bool preserveLineEndings = true;
    std::vector<std::string> exclusions{"third_party/**", "vendor/**", "generated/**"};
};

const char *ruleName(Rule rule);
llvm::Expected<Config> parseConfig(llvm::StringRef yaml, llvm::StringRef filename);
llvm::Expected<Config> loadConfig(llvm::StringRef source, llvm::StringRef explicitPath = {});
std::string dumpConfig(const Config &config);

struct Statement {
    FileId file = 0;
    Extent bytes;
    Kind kind = Kind::Unknown;
    StorageSet reads, writes, definitions;
    StorageSet receivers, localInputReceivers;
    StorageSet header, firstBody, wholeBody;

    // Clip the indexed run of file-wide token line intervals to physical.
    // Shared immutable storage keeps deeply nested summaries compact.
    struct {
        std::shared_ptr<const std::vector<Extent>> intervals;
        Extent index;
        Extent physical;
    } tokenLines;

    bool implicit = false;
    bool dependent = false;
    bool macro = false;
    bool unknown = false;
};

// Each block owns N+1 boundaries for N statements. Inter-statement boundary
// i precedes statement i. The opening and closing edges have indices 0 and N.
struct Boundary {
    FileId file = 0;
    Extent gap;
    unsigned emptyLines = 0;
    bool protectedGap = false;
    bool sameLine = false;
    std::optional<std::size_t> inlineIndent;
    bool errorCheck = false;
    bool resourceUse = false;
    bool stackedCaseLabels = false;
    std::optional<unsigned> precedingCaseLines;
};

struct Block {
    std::vector<Statement> statements;
    std::vector<Boundary> boundaries;
    unsigned tokenLineCount = 0;
};

struct AnalysisInput {
    std::vector<Block> blocks;
    // Storage IDs are one-based indexes within a translation unit.
    std::vector<StoragePath> storagePaths;
};

struct AnalysisResult {
    std::vector<Block> blocks;
    std::vector<StoragePath> storagePaths;
};

enum class Action { Preserve, Cuddle, Separate, Normalize, Protected };

struct Decision {
    Boundary boundary;
    Action action = Action::Preserve;
    Rule rule = Rule::ExcessWhitespace;
    unsigned expectedEmptyLines = 0;
    const char *reason = "";
};

struct Edit {
    FileId file = 0;
    Extent bytes;
    std::string replacement;
    Rule rule = Rule::ExcessWhitespace;
};

llvm::Expected<AnalysisResult> analyze(const AnalysisInput &input, const Config &config);
llvm::Expected<std::vector<Decision>> plan(const AnalysisResult &result, const Config &config);

} // namespace wsl
