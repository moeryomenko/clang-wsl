#include "wsl/Format.h"

#include "wsl/Ast.h"

#include "clang/AST/ASTConsumer.h"
#include "clang/Basic/FileManager.h"
#include "clang/Basic/Version.h"
#include "clang/Format/Format.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/FrontendAction.h"
#include "clang/Lex/Preprocessor.h"
#include "clang/Tooling/ArgumentsAdjusters.h"
#include "clang/Tooling/Tooling.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/VirtualFileSystem.h"

#include <limits>

namespace wsl {
namespace {
using namespace clang;

llvm::Error failure(Status status, llvm::StringRef path, llvm::Error error) {
    return llvm::make_error<Failure>(status, path.str(), 0, llvm::toString(std::move(error)));
}

struct Parsed {
    AstAnalysis ast;
    LangOptions lang;
};

class InspectAction final : public ASTFrontendAction {
  public:
    InspectAction(llvm::StringRef path, const Config &config,
                  std::optional<llvm::Expected<Parsed>> &result)
        : path(path), config(config), result(result) {
    }

    std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance &compiler, StringRef) override {
        compiler.getPreprocessor().addPPCallbacks(
            collectProtection(compiler.getSourceManager(), compiler.getLangOpts(), marks));
        return std::make_unique<ASTConsumer>();
    }

    void EndSourceFileAction() override {
        auto &compiler = getCompilerInstance();
        if (compiler.getDiagnostics().hasErrorOccurred())
            return;
        auto &sm = compiler.getSourceManager();
        const auto entry = compiler.getFileManager().getOptionalFileRef(path);
        const auto file = entry ? sm.translateFile(*entry) : FileID{};
        if (file.isInvalid()) {
            result.emplace(llvm::make_error<Failure>(Status::Context, path.str(), 0,
                                                     "source is absent from the compilation unit"));
            return;
        }
        auto ast = collectAst(compiler.getASTContext(), file, path, config, marks);
        if (!ast)
            result.emplace(failure(Status::Safety, path, ast.takeError()));
        else
            result.emplace(Parsed{std::move(*ast), compiler.getLangOpts()});
    }

  private:
    llvm::StringRef path;
    const Config &config;
    std::optional<llvm::Expected<Parsed>> &result;
    std::vector<PPMark> marks;
};

llvm::Expected<std::vector<std::string>> arguments(const Compilation &command,
                                                   llvm::StringRef path) {
    if (command.arguments.empty() || command.directory.empty())
        return llvm::make_error<Failure>(Status::Context, path.str(), 0,
                                         "missing compilation context");
    const auto executable = llvm::sys::path::filename(command.arguments.front());
    const auto driver = executable.rsplit('-');
    const auto name = !driver.second.empty() && llvm::all_of(driver.second, llvm::isDigit)
                          ? driver.first
                          : executable;
    if (name != "clang" && name != "clang++" && name != "cc" && name != "c++" && name != "gcc" &&
        name != "g++")
        return llvm::make_error<Failure>(Status::Context, path.str(), 0,
                                         "unsupported compiler command: " + executable.str());

    for (const llvm::StringRef arg : llvm::drop_begin(command.arguments))
        if (arg.starts_with("@") || arg.starts_with("--config") || arg.starts_with("-fplugin") ||
            arg.starts_with("-fpass-plugin") || arg == "-load" || arg == "--driver-mode=cl")
            return llvm::make_error<Failure>(Status::Context, path.str(), 0,
                                             "unsupported compiler argument: " + arg.str());

    auto adjusted = tooling::getClangStripOutputAdjuster()(command.arguments, path);
    adjusted = tooling::getClangStripDependencyFileAdjuster()(adjusted, path);
    adjusted = tooling::getClangSyntaxOnlyAdjuster()(adjusted, path);
    adjusted = tooling::getStripPluginsAdjuster()(adjusted, path);
    const bool cxx = name.ends_with("++");
    adjusted[0] = WSL_CLANG_PATH;
    if (cxx)
        adjusted.insert(adjusted.begin() + 1, "--driver-mode=g++");
    if (llvm::none_of(adjusted, [](llvm::StringRef arg) {
            return arg == "-resource-dir" || arg.starts_with("-resource-dir=");
        }))
        adjusted.insert(adjusted.begin() + 1, "-resource-dir=" WSL_RESOURCE_DIR);
    return adjusted;
}

llvm::Expected<Parsed> parse(llvm::StringRef path, llvm::StringRef code, const Compilation &command,
                             const Config &config) {
    auto adjusted = arguments(command, path);
    if (!adjusted)
        return adjusted.takeError();
    auto physical = llvm::vfs::createPhysicalFileSystem();
    if (const auto error = physical->setCurrentWorkingDirectory(command.directory))
        return llvm::make_error<Failure>(Status::Context, path.str(), 0,
                                         command.directory + ": " + error.message());
    auto overlay = llvm::makeIntrusiveRefCnt<llvm::vfs::OverlayFileSystem>(
        llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem>(physical.release()));
    auto memory = llvm::makeIntrusiveRefCnt<llvm::vfs::InMemoryFileSystem>();
    memory->addFile(path, 0, llvm::MemoryBuffer::getMemBufferCopy(code, path));
    overlay->pushOverlay(memory);
    if (const auto error = overlay->setCurrentWorkingDirectory(command.directory))
        return llvm::make_error<Failure>(Status::Context, path.str(), 0, error.message());
    FileSystemOptions fileOptions;
    fileOptions.WorkingDir = command.directory;
    auto files = llvm::makeIntrusiveRefCnt<FileManager>(fileOptions, overlay);
    std::optional<llvm::Expected<Parsed>> result;
    tooling::ToolInvocation invocation(
        std::move(*adjusted), std::make_unique<InspectAction>(path, config, result), files.get());
    const bool ok = invocation.run();
    if (!ok || !result) {
        if (result && !*result)
            return result->takeError();
        return llvm::make_error<Failure>(Status::Parse, path.str(), 0, "frontend rejected input");
    }
    return std::move(*result);
}

void strictStyle(format::FormatStyle &style, const Source &original, const Config &config) {
    style.SortIncludes.Enabled = false;
    style.SortUsingDeclarations = format::FormatStyle::SUD_Never;
    style.InsertBraces = false;
    style.RemoveBracesLLVM = false;
    style.RemoveParentheses = format::FormatStyle::RPS_Leave;
    style.RemoveSemicolon = false;
    style.InsertTrailingCommas = format::FormatStyle::TCS_None;
    style.FixNamespaceComments = false;
    style.QualifierAlignment = format::FormatStyle::QAS_Leave;
    style.ReflowComments = format::FormatStyle::RCS_Never;
    style.RawStringFormats.clear();
    style.IntegerLiteralSeparator = {};
    style.SkipMacroDefinitionBody = true;
    if (config.preserveLineEndings)
        style.LineEnding =
            original.crlf ? format::FormatStyle::LE_CRLF : format::FormatStyle::LE_LF;
}

std::vector<Extent> mapRanges(const tooling::Replacements &changes,
                              const std::vector<Extent> &ranges) {
    std::vector<Extent> result;
    result.reserve(ranges.size());
    for (const auto range : ranges)
        result.push_back({changes.getShiftedCodePosition(range.begin),
                          changes.getShiftedCodePosition(range.end)});
    return result;
}

std::size_t originalOffset(const tooling::Replacements &changes, std::size_t offset) {
    std::size_t originalEnd = 0, stagedEnd = 0;
    for (const auto &edit : changes) {
        const auto stagedStart = stagedEnd + edit.getOffset() - originalEnd;
        if (offset <= stagedStart)
            break;
        stagedEnd = stagedStart + edit.getReplacementText().size();
        if (offset < stagedEnd)
            return edit.getOffset();
        originalEnd = edit.getOffset() + edit.getLength();
    }
    return originalEnd + offset - stagedEnd;
}

llvm::Expected<tooling::Replacements> conventional(llvm::StringRef path, llvm::StringRef code,
                                                   const Parsed &original,
                                                   const FormatOptions &opts) {
    auto style = format::getStyle(opts.style, path, "LLVM", code);
    if (!style)
        return failure(Status::Configuration, path, style.takeError());
    if (style->Language != format::FormatStyle::LK_Cpp &&
        style->Language != format::FormatStyle::LK_C)
        return llvm::make_error<Failure>(Status::Configuration, path.str(), 0,
                                         "expected a C/C++ style");
    strictStyle(*style, original.ast.source, opts.config);
    std::vector<tooling::Range> ranges;
    for (const auto range : opts.ranges)
        ranges.emplace_back(range.begin, range.end - range.begin);
    if (ranges.empty())
        ranges.emplace_back(0, code.size());
    format::FormattingAttemptStatus status;
    auto changes = format::reformat(*style, code, ranges, path, &status);
    if (!status.FormatComplete)
        return llvm::make_error<Failure>(Status::Parse, path.str(), 0,
                                         "LibFormat could not format all requested ranges");
    if (auto error =
            validateReplacements(original.ast.source, changes,
                                 opts.config.expandRanges ? std::vector<Extent>{} : opts.ranges))
        return failure(Status::Safety, path, std::move(error));
    return changes;
}
} // namespace

llvm::StringRef compilerPath() {
    return WSL_CLANG_PATH;
}

llvm::StringRef versionMetadata() {
    return "clang-wsl-format " WSL_VERSION " (LLVM " WSL_LLVM_VERSION ", target=" WSL_LLVM_TARGET
           ", RTTI=" WSL_LLVM_RTTI ", EH=" WSL_LLVM_EH ", shared LLVM/clang-cpp)";
}

llvm::Expected<FormatResult> formatFile(llvm::StringRef path, llvm::StringRef code,
                                        const Compilation &command, const FormatOptions &opts) {
    if (!llvm::StringRef(clang::getClangFullVersion()).contains("version " WSL_LLVM_SERIES "."))
        return llvm::make_error<Failure>(Status::ABI, path.str(), 0,
                                         "loaded Clang does not match " WSL_LLVM_SERIES ".x");
    if (code.size() >= std::numeric_limits<unsigned>::max() / 2)
        return llvm::make_error<Failure>(Status::Safety, path.str(), 0,
                                         "source exceeds offset limit");
    for (const auto range : opts.ranges)
        if (range.begin > range.end || range.end > code.size())
            return llvm::make_error<Failure>(Status::Configuration, path.str(), range.begin,
                                             "range exceeds source buffer");

    auto parsed = parse(path, code, command, opts.config);
    if (!parsed)
        return parsed.takeError();
    Parsed original = std::move(*parsed);
    FormatResult result;
    std::string intermediate = code.str();
    tooling::Replacements formatted;
    if (opts.mode != Mode::WslOnly) {
        auto changes = conventional(path, code, original, opts);
        if (!changes) {
            auto error = changes.takeError();
            if (!opts.fallbackWslOnly || opts.mode != Mode::Full)
                return error;
            bool fallback = false;
            auto remaining =
                llvm::handleErrors(std::move(error), [&](const Failure &problem) -> llvm::Error {
                    if (problem.status != Status::Safety)
                        return llvm::make_error<Failure>(problem.status, problem.file,
                                                         problem.offset, problem.reason);
                    fallback = true;
                    result.notices.push_back("using WSL-only: " + problem.reason);
                    return llvm::Error::success();
                });
            if (remaining)
                return remaining;
            if (!fallback)
                return llvm::make_error<Failure>(Status::Safety, path.str(), 0,
                                                 "LibFormat rejected");
        } else {
            formatted = std::move(*changes);
            auto text = tooling::applyAllReplacements(code, formatted);
            if (!text)
                return failure(Status::Safety, path, text.takeError());
            if (auto error = validateTokens(original.ast.source, *text, original.lang))
                return failure(Status::Safety, path, std::move(error));
            intermediate = std::move(*text);
        }
    }

    if (opts.mode == Mode::ClangFormatOnly) {
        if (opts.reparse && intermediate != code)
            if (auto final = parse(path, intermediate, command, opts.config); !final)
                return final.takeError();
        result.text = std::move(intermediate);
        result.replacements = std::move(formatted);
        return result;
    }

    std::optional<Parsed> reparsed;
    if (intermediate != code) {
        auto working = parse(path, intermediate, command, opts.config);
        if (!working)
            return working.takeError();
        reparsed.emplace(std::move(*working));
        auto &source = reparsed->ast.source;
        const auto protectedRanges = mapRanges(formatted, original.ast.source.protection);
        source.protection.insert(source.protection.end(), protectedRanges.begin(),
                                 protectedRanges.end());
        source.normalizeProtection();
        for (auto &block : reparsed->ast.input.blocks)
            for (auto &boundary : block.boundaries)
                boundary.protectedGap |= source.protectedGap(boundary.gap);
    }

    const auto &working = reparsed ? *reparsed : original;
    auto analysis = analyze(working.ast.input, opts.config);
    if (!analysis)
        return failure(Status::Safety, path, analysis.takeError());
    auto decisions = plan(*analysis, opts.config);
    if (!decisions)
        return failure(Status::Safety, path, decisions.takeError());
    const auto ranges =
        opts.config.expandRanges ? std::vector<Extent>{} : mapRanges(formatted, opts.ranges);
    auto edits = buildEdits(working.ast.source, *decisions, ranges,
                            opts.mode == Mode::Full && result.notices.empty());
    if (!edits)
        return failure(Status::Safety, path, edits.takeError());
    auto output = tooling::applyAllReplacements(intermediate, *edits);
    if (!output)
        return failure(Status::Safety, path, output.takeError());
    if (auto error = validateTokens(original.ast.source, *output, original.lang))
        return failure(Status::Safety, path, std::move(error));

    auto composed = formatted.merge(*edits);
    if (auto error =
            validateReplacements(original.ast.source, composed,
                                 opts.config.expandRanges ? std::vector<Extent>{} : opts.ranges))
        return failure(Status::Safety, path, std::move(error));
    auto direct = tooling::applyAllReplacements(code, composed);
    if (!direct)
        return failure(Status::Safety, path, direct.takeError());
    if (*direct != *output)
        return llvm::make_error<Failure>(Status::Safety, path.str(), 0,
                                         "replacement composition mismatch");
    if (opts.reparse && *output != code)
        if (auto final = parse(path, *output, command, opts.config); !final)
            return final.takeError();

    std::set<Extent> changedGaps;
    for (const auto &edit : *edits)
        changedGaps.insert({edit.getOffset(), edit.getOffset() + edit.getLength()});
    for (const auto &decision : *decisions) {
        const auto gap = decision.boundary.gap;
        if (decision.action != Action::Protected && decision.action != Action::Preserve &&
            changedGaps.erase(gap))
            result.explanations.push_back({decision.rule, originalOffset(formatted, gap.begin),
                                           decision.boundary.emptyLines,
                                           decision.expectedEmptyLines, decision.reason});
    }
    if (opts.config.reportSkippedRegions && !original.ast.source.protection.empty())
        result.notices.push_back("protected source intervals were excluded from edits");
    result.text = std::move(*output);
    for (const auto &edit : composed)
        if (edit.getReplacementText() != code.substr(edit.getOffset(), edit.getLength()))
            if (auto error = result.replacements.add(edit))
                return failure(Status::Safety, path, std::move(error));
    return result;
}
} // namespace wsl
