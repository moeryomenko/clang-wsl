#include "FileIO.h"

#include "clang/Tooling/CompilationDatabase.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

#include <filesystem>
#include <set>

namespace {
using namespace wsl;
namespace fs = std::filesystem;
namespace cl = llvm::cl;
using llvm::StringRef;

cl::OptionCategory category("clang-wsl-format options");
cl::list<std::string> files(cl::Positional, cl::desc("[files...]"), cl::ZeroOrMore,
                            cl::cat(category));
cl::opt<bool> inplace("i", cl::desc("Format files in place"), cl::cat(category));
cl::opt<std::string> database("p", cl::desc("Compilation database directory"), cl::cat(category));
cl::opt<std::string> style("style", cl::init("file"), cl::cat(category));
cl::opt<std::string> configPath("wsl-config", cl::cat(category));
cl::opt<Mode>
    mode("mode", cl::init(Mode::Full),
         cl::values(clEnumValN(Mode::Full, "full", "Run LibFormat and WSL"),
                    clEnumValN(Mode::WslOnly, "wsl-only", "Run WSL only"),
                    clEnumValN(Mode::ClangFormatOnly, "clang-format-only", "Run LibFormat only")),
         cl::cat(category));
cl::opt<bool> dryRun("dry-run", cl::desc("Check without writing"), cl::cat(category));
cl::opt<bool> werror("Werror", cl::desc("Exit 1 when changes are required"), cl::cat(category));
cl::opt<bool> diff("diff", cl::desc("Print a unified diff"), cl::cat(category));
cl::opt<bool> explain("explain", cl::desc("Explain whitespace decisions on stderr"),
                      cl::cat(category));
cl::opt<std::string> assume("assume-filename", cl::desc("Path to overlay for stdin"),
                            cl::cat(category));
cl::list<std::string> lines("lines", cl::desc("Inclusive one-based line range N:M"),
                            cl::cat(category));
cl::opt<unsigned> offset("offset", cl::cat(category));
cl::opt<unsigned> length("length", cl::cat(category));
cl::opt<bool> xml("output-replacements-xml", cl::cat(category));
cl::opt<bool> json("output-replacements-json", cl::cat(category));
cl::opt<bool> dump("dump-config", cl::cat(category));
cl::opt<unsigned> selection("compile-command",
                            cl::desc("Zero-based compilation database command index"),
                            cl::cat(category));
cl::list<std::string> tus("tu", cl::desc("Translation unit that includes the requested header"),
                          cl::cat(category));
cl::opt<bool> fallback("fallback-wsl-only",
                       cl::desc("Use WSL-only on a LibFormat protection conflict"),
                       cl::cat(category));
cl::opt<bool> reparse("verify-parse", cl::desc("Reparse final source before output"),
                      cl::cat(category));
cl::opt<bool> expand("expand-ranges",
                     cl::desc("Allow LibFormat and WSL to expand requested ranges"),
                     cl::cat(category));

llvm::Error problem(Status status, StringRef message, StringRef file = {}) {
    return llvm::make_error<Failure>(status, file.str(), 0, message.str());
}

int report(llvm::Error error) {
    auto status = Status::Configuration;
    llvm::handleAllErrors(
        std::move(error),
        [&](const Failure &failure) {
            failure.log(llvm::errs());
            llvm::errs() << '\n';
            status = failure.status;
        },
        [&](const llvm::ErrorInfoBase &other) {
            other.log(llvm::errs());
            llvm::errs() << '\n';
        });
    return static_cast<int>(status);
}

bool headerPath(StringRef path) {
    const auto extension = llvm::sys::path::extension(path);
    return extension.equals_insensitive(".h") || extension.equals_insensitive(".hh") ||
           extension.equals_insensitive(".hpp") || extension.equals_insensitive(".hxx") ||
           extension.equals_insensitive(".inc") || extension.equals_insensitive(".ipp") ||
           extension.equals_insensitive(".tpp");
}

llvm::Expected<Compilation> compilation(StringRef path, const std::string &directory,
                                        const std::string &tu,
                                        const std::vector<std::string> &explicitArgs,
                                        bool explicitCommand) {
    const auto contextPath =
        tu.empty() ? path.str() : (fs::path(directory) / tu).lexically_normal().string();
    if (explicitCommand) {
        std::vector<std::string> args{compilerPath().str()};
        args.insert(args.end(), explicitArgs.begin(), explicitArgs.end());
        args.push_back(contextPath);
        return Compilation{directory, std::move(args)};
    }
    if (headerPath(path) && tu.empty())
        return problem(Status::Context, "headers require --tu or explicit compiler arguments",
                       path);
    std::string error;
    auto db = database.empty()
                  ? clang::tooling::CompilationDatabase::autoDetectFromSource(contextPath, error)
                  : clang::tooling::CompilationDatabase::loadFromDirectory(database, error);
    if (!db)
        return problem(Status::Context, error, path);
    const auto commands = db->getCompileCommands(contextPath);
    if (commands.empty())
        return problem(Status::Context, "no compilation command for " + contextPath, path);
    if (selection.getNumOccurrences() == 0 && commands.size() != 1)
        return problem(Status::Context, "multiple compilation commands; select --compile-command",
                       path);
    if (selection >= commands.size())
        return problem(Status::Context, "compilation command index is out of bounds", path);
    const auto &command = commands[selection];
    return Compilation{command.Directory, command.CommandLine};
}

llvm::Expected<std::vector<Extent>> ranges(StringRef text) {
    if (offset.getNumOccurrences()) {
        const auto start = static_cast<std::size_t>(offset);
        const auto count = static_cast<std::size_t>(length);
        if (start > text.size() || count == 0 || count > text.size() - start)
            return problem(Status::Configuration, "invalid byte range");
        return std::vector<Extent>{{start, start + count}};
    }
    std::vector<Extent> result;
    if (lines.empty())
        return result;
    std::vector<std::size_t> starts{0};
    for (std::size_t i = 0; i < text.size(); ++i)
        if (text[i] == '\n' && i + 1 != text.size())
            starts.push_back(i + 1);
    for (StringRef range : lines) {
        const auto [low, high] = range.split(':');
        std::size_t first = 0, last = 0;
        if (low.getAsInteger(10, first) || high.getAsInteger(10, last) || first == 0 ||
            last < first || last > starts.size())
            return problem(Status::Configuration, "invalid line range: " + range.str());
        result.push_back({starts[first - 1], last < starts.size() ? starts[last] : text.size()});
    }
    std::sort(result.begin(), result.end());
    std::vector<Extent> merged;
    for (const auto range : result)
        if (!merged.empty() && range.begin <= merged.back().end)
            merged.back().end = std::max(range.end, merged.back().end);
        else
            merged.push_back(range);
    return merged;
}

void xmlEscape(llvm::raw_ostream &out, StringRef text) {
    for (char c : text) {
        switch (c) {
        case '&':
            out << "&amp;";
            break;
        case '<':
            out << "&lt;";
            break;
        case '>':
            out << "&gt;";
            break;
        case '"':
            out << "&quot;";
            break;
        case '\r':
            out << "&#13;";
            break;
        case '\n':
            out << "&#10;";
            break;
        case '\t':
            out << "&#9;";
            break;
        default:
            out << c;
            break;
        }
    }
}

std::vector<StringRef> physicalLines(StringRef text) {
    std::vector<StringRef> result;
    while (!text.empty()) {
        const auto end = text.find('\n');
        const auto length = end == StringRef::npos ? text.size() : end + 1;
        result.push_back(text.take_front(length));
        text = text.drop_front(length);
    }
    return result;
}

void printDiff(StringRef file, StringRef before, StringRef after) {
    if (before == after)
        return;
    auto &out = llvm::outs();
    const auto oldLines = physicalLines(before), newLines = physicalLines(after);
    const auto prefix =
        std::mismatch(oldLines.begin(), oldLines.end(), newLines.begin(), newLines.end()).first -
        oldLines.begin();
    std::size_t oldEnd = oldLines.size(), newEnd = newLines.size();
    while (oldEnd > static_cast<std::size_t>(prefix) && newEnd > static_cast<std::size_t>(prefix) &&
           oldLines[oldEnd - 1] == newLines[newEnd - 1]) {
        --oldEnd;
        --newEnd;
    }
    const auto first = prefix > 3 ? prefix - 3 : 0;
    const auto trailing = std::min<std::size_t>(3, oldLines.size() - oldEnd);
    const auto oldCount = oldEnd + trailing - first, newCount = newEnd + trailing - first;
    out << "--- " << file << "\n+++ " << file << "\n@@ -" << first + (oldCount != 0) << ','
        << oldCount << " +" << first + (newCount != 0) << ',' << newCount << " @@\n";
    const auto printLine = [&](char marker, StringRef line) {
        out << marker << line;
        if (!line.ends_with("\n"))
            out << "\n\\ No newline at end of file\n";
    };
    for (std::size_t i = first; i < static_cast<std::size_t>(prefix); ++i)
        printLine(' ', oldLines[i]);
    for (std::size_t i = prefix; i < oldEnd; ++i)
        printLine('-', oldLines[i]);
    for (std::size_t i = prefix; i < newEnd; ++i)
        printLine('+', newLines[i]);
    for (std::size_t i = oldEnd; i < oldEnd + trailing; ++i)
        printLine(' ', oldLines[i]);
}

struct Output {
    FileSnapshot file;
    FormatResult result;
};

void printOutput(const std::vector<Output> &outputs) {
    if (json) {
        llvm::json::Array entries;
        for (const auto &output : outputs) {
            llvm::json::Array edits;
            for (const auto &edit : output.result.replacements)
                edits.emplace_back(llvm::json::Object{{"offset", edit.getOffset()},
                                                      {"length", edit.getLength()},
                                                      {"text", edit.getReplacementText().str()}});
            entries.emplace_back(
                llvm::json::Object{{"file", output.file.path}, {"replacements", std::move(edits)}});
        }
        llvm::outs() << llvm::json::Value(llvm::json::Object{{"files", std::move(entries)}})
                     << '\n';
    } else if (xml) {
        auto &out = llvm::outs();
        out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<replacements "
               "incomplete_format=\"false\">\n";
        for (const auto &output : outputs) {
            for (const auto &edit : output.result.replacements) {
                out << "<replacement offset='" << edit.getOffset() << "' length='"
                    << edit.getLength() << "' file=\"";
                xmlEscape(out, output.file.path);
                out << "\">";
                xmlEscape(out, edit.getReplacementText());
                out << "</replacement>\n";
            }
        }
        out << "</replacements>\n";
    } else if (diff) {
        for (const auto &output : outputs)
            printDiff(output.file.path, output.file.text, output.result.text);
    } else if (!inplace && !dryRun) {
        llvm::outs() << outputs.front().result.text;
    }
}

llvm::Expected<int> run(const std::vector<std::string> &explicitArgs, bool explicitCommand) {
    if (inplace + dryRun + diff + xml + json + dump > 1 || (inplace && werror))
        return problem(Status::Configuration, "conflicting output or enforcement options");
    if (offset.getNumOccurrences() != length.getNumOccurrences() ||
        (!lines.empty() && offset.getNumOccurrences()))
        return problem(Status::Configuration,
                       "choose --lines or provide both --offset and --length");
    if (explicitCommand && (!database.empty() || selection.getNumOccurrences()))
        return problem(Status::Configuration,
                       "compiler arguments after -- conflict with database options");

    std::error_code ec;
    const auto cwd = fs::current_path(ec);
    if (ec)
        return problem(Status::IO, ec.message());
    if (dump) {
        if (files.size() > 1)
            return problem(Status::Configuration, "--dump-config accepts at most one file");
        const auto location = files.empty() || files.front() == "-"
                                  ? (assume.empty() ? ".clang-wsl-stdin" : assume.getValue())
                                  : files.front();
        auto config = loadConfig(location, configPath);
        if (!config)
            return config.takeError();
        if (expand.getNumOccurrences())
            config->expandRanges = expand;
        llvm::outs() << dumpConfig(*config);
        return 0;
    }

    if (files.empty() && !assume.empty())
        files.push_back("-");
    if (files.empty())
        return problem(Status::Configuration, "expected a file or stdin with --assume-filename");
    if (files.size() > 1 && (!inplace && !dryRun && !diff && !xml && !json))
        return problem(Status::Configuration,
                       "multiple files require -i, --dry-run, --diff or replacements");
    if ((!lines.empty() || offset.getNumOccurrences() || !tus.empty()) && files.size() != 1)
        return problem(Status::Configuration, "range and TU options require a single input");
    if (!assume.empty() && (files.size() != 1 || files.front() != "-"))
        return problem(Status::Configuration, "--assume-filename requires stdin");

    std::vector<Output> outputs;
    std::set<std::string> seen;
    bool violation = false;
    for (const auto &argument : files) {
        const bool stdin = argument == "-";
        if (stdin && (assume.empty() || inplace || files.size() != 1))
            return problem(Status::Configuration,
                           "stdin requires --assume-filename and cannot use -i");
        const auto path =
            (cwd / (stdin ? assume.getValue() : argument)).lexically_normal().string();
        if (!seen.insert(path).second)
            return problem(Status::Configuration, "duplicate input", path);
        FileSnapshot source;
        if (stdin) {
            auto buffer = llvm::MemoryBuffer::getSTDIN();
            if (!buffer)
                return problem(Status::IO, buffer.getError().message(), path);
            source.path = path;
            source.text = (*buffer)->getBuffer().str();
        } else {
            auto file = readFile(path);
            if (!file)
                return file.takeError();
            source = std::move(*file);
        }
        auto cfg = loadConfig(path, configPath);
        if (!cfg)
            return cfg.takeError();
        if (expand.getNumOccurrences())
            cfg->expandRanges = expand;
        auto requested = ranges(source.text);
        if (!requested)
            return requested.takeError();
        if (cfg->enabled(Rule::CuddleLimit) && cfg->cuddleMaxStatements == 0 &&
            cfg->enabled(Rule::ErrorCheck))
            llvm::errs() << path << ": CuddleMaxStatements=0 overrides ErrorCheck cuddling\n";
        const FormatOptions options{*cfg, mode, style, std::move(*requested), fallback, reparse};
        std::optional<FormatResult> result;
        const auto contexts = tus.empty() ? std::vector<std::string>{""}
                                          : std::vector<std::string>(tus.begin(), tus.end());
        for (const auto &tu : contexts) {
            auto command = compilation(path, cwd.string(), tu, explicitArgs, explicitCommand);
            if (!command)
                return command.takeError();
            auto candidate = formatFile(path, source.text, *command, options);
            if (!candidate)
                return candidate.takeError();
            if (result && (result->text != candidate->text ||
                           result->explanations != candidate->explanations))
                return problem(Status::Safety, "translation-unit whitespace decisions disagree",
                               path);
            if (!result)
                result.emplace(std::move(*candidate));
        }
        violation |= result->text != source.text;
        for (const auto &notice : result->notices)
            llvm::errs() << path << ": " << notice << '\n';
        if (explain) {
            for (const auto &decision : result->explanations)
                llvm::errs() << path << ':' << decision.offset << ": " << ruleName(decision.rule)
                             << ": found " << decision.actual << " empty line(s), expected "
                             << decision.expected << " (" << decision.reason << ")\n";
        }
        outputs.push_back({std::move(source), std::move(*result)});
    }
    if (inplace) {
        for (const auto &output : outputs)
            if (auto error = writeFile(output.file, output.result.text))
                return error;
    } else if (dryRun && violation) {
        for (const auto &output : outputs)
            if (output.file.text != output.result.text)
                llvm::errs() << output.file.path << ": formatting changes required\n";
    }
    printOutput(outputs);
    return violation && werror ? static_cast<int>(Status::Violations) : 0;
}
} // namespace

int main(int argc, char **argv) {
    cl::HideUnrelatedOptions(category);
    cl::SetVersionPrinter([](llvm::raw_ostream &out) {
        out << versionMetadata() << '\n';
    });
    int delimiter = 1;
    while (delimiter < argc && StringRef(argv[delimiter]) != "--")
        ++delimiter;
    if (!cl::ParseCommandLineOptions(delimiter, argv, "Semantic C and C++ vertical whitespace\n",
                                     &llvm::errs()))
        return static_cast<int>(Status::Configuration);
    std::vector<std::string> compilerArguments;
    for (int i = delimiter + 1; i < argc; ++i)
        compilerArguments.emplace_back(argv[i]);
    auto status = run(compilerArguments, delimiter < argc);
    if (!status)
        return report(status.takeError());
    llvm::outs().flush();
    if (llvm::outs().has_error()) {
        llvm::errs() << "cannot write standard output\n";
        llvm::outs().clear_error();
        return static_cast<int>(Status::IO);
    }
    return *status;
}
