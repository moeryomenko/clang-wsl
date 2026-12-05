#include "wsl/Core.h"

#include "llvm/ADT/StringRef.h"
#include "llvm/Support/GlobPattern.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/YAMLParser.h"
#include "llvm/Support/YAMLTraits.h"
#include "llvm/Support/raw_ostream.h"

#include <filesystem>
#include <set>
#include <system_error>

LLVM_YAML_IS_SEQUENCE_VECTOR(wsl::ErrorPattern)
LLVM_YAML_IS_SEQUENCE_VECTOR(wsl::ResourcePattern)

namespace wsl {
namespace {
constexpr std::array names{"LeadingWhitespace",
                           "TrailingWhitespace",
                           "ExcessWhitespace",
                           "Assignment",
                           "Declaration",
                           "Expression",
                           "If",
                           "Loop",
                           "Switch",
                           "Return",
                           "Branch",
                           "Label",
                           "ErrorCheck",
                           "RAII",
                           "Coroutine",
                           "Exception",
                           "CuddleLimit",
                           "Case",
                           "AfterBlock",
                           "AfterExpression",
                           "AssignmentExclusive",
                           "CuddleGroup"};
static_assert(names.size() == static_cast<std::size_t>(Rule::Count));

template <unsigned Index> struct Section {
    Config &config;
};

struct Document {
    Config config;
    unsigned version = 1;
};

bool validateScalarTypes(llvm::yaml::Node *node, llvm::StringRef parent, llvm::StringRef key,
                         llvm::yaml::Stream &stream) {
    using namespace llvm;
    using namespace llvm::yaml;
    if (!node)
        return false;
    if (!node->getRawTag().empty() || !node->getAnchor().empty() || isa<AliasNode>(node)) {
        stream.printError(node, "tags, anchors and aliases are unsupported");
        return false;
    }
    if (auto *mapping = dyn_cast<MappingNode>(node)) {
        std::set<std::string> keys;
        for (auto &entry : *mapping) {
            auto *field = dyn_cast_or_null<ScalarNode>(entry.getKey());
            if (!field) {
                stream.printError(node, "expected a scalar field name");
                return false;
            }
            SmallString<32> buffer;
            const auto name = field->getValue(buffer);
            if (!keys.insert(name.str()).second) {
                stream.printError(field, "duplicate field");
                return false;
            }
            if (!validateScalarTypes(entry.getValue(), key, name, stream))
                return false;
        }
    } else if (auto *sequence = dyn_cast<SequenceNode>(node)) {
        for (auto &entry : *sequence)
            if (!validateScalarTypes(&entry, key, {}, stream))
                return false;
    } else if (const auto *scalar = dyn_cast<ScalarNode>(node)) {
        const auto raw = scalar->getRawValue();
        const bool plain = !raw.starts_with("'") && !raw.starts_with("\"");
        const bool boolean = parent == "Rules" || parent == "Safety" || parent == "Formatting" ||
                             key == "AllowFirstInBlock" || key == "AllowWholeBlock";
        const bool integer = key == "Version" || key.ends_with("Lines") ||
                             key == "CuddleMaxStatements" || key == "ArgumentIndex" ||
                             key == "CompareInteger";
        const bool boolText = raw.equals_insensitive("true") || raw.equals_insensitive("false");
        std::int64_t intValue;
        double floatValue;
        const bool numeric = !raw.getAsInteger(0, intValue) || !raw.getAsDouble(floatValue);
        if ((boolean && (!plain || !boolText)) || (integer && !plain) ||
            (!boolean && !integer && plain &&
             (boolText || numeric || raw.equals_insensitive("null") || raw == "~"))) {
            stream.printError(node, "scalar has the wrong type");
            return false;
        }
    }
    return true;
}

void logYaml(const llvm::SMDiagnostic &diagnostic, void *data) {
    llvm::raw_string_ostream out(*static_cast<std::string *>(data));
    out << diagnostic.getLineNo() << ':' << diagnostic.getColumnNo() + 1 << ": "
        << diagnostic.getMessage() << '\n';
}

bool identifier(llvm::StringRef text) {
    auto head = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
    };
    return !text.empty() && head(text.front()) && llvm::all_of(text.drop_front(), [&](char c) {
        return head(c) || (c >= '0' && c <= '9');
    });
}

bool qualified(llvm::StringRef text) {
    if (!text.consume_front("::"))
        return false;
    while (true) {
        const auto split = text.split("::");
        if (!identifier(split.first))
            return false;
        if (split.first.size() == text.size())
            return true;
        text = split.second;
    }
}

std::string validate(const Document &document) {
    const auto &c = document.config;
    if (document.version != 1)
        return "Version must be 1";
    if (c.maxEmptyLines > 10000 || c.branchMaxLines > 10000 || c.caseMaxLines > 10000 ||
        c.cuddleMaxStatements > 10000)
        return "formatting limits must be between 0 and 10000";
    if (c.maxEmptyLines == 0) {
        for (auto rule : {Rule::Assignment, Rule::Declaration, Rule::Expression, Rule::If,
                          Rule::Loop, Rule::Switch, Rule::Return, Rule::Branch, Rule::Label,
                          Rule::Coroutine, Rule::Exception, Rule::CuddleLimit, Rule::Case,
                          Rule::AfterBlock, Rule::AfterExpression}) {
            if (c.enabled(rule))
                return "MaxEmptyLines must be at least 1 when separation rules are enabled";
        }
    }
    for (const auto *types : {&c.resultTypes, &c.resourceTypes, &c.lineSensitiveAPIs}) {
        for (const auto &type : *types)
            if (!qualified(type))
                return "expected an exact qualified type name";
    }
    for (const auto &pattern : c.errorPatterns) {
        if ((!pattern.acquisitionFunction && !pattern.resultType) ||
            (!pattern.predicateMethod && !pattern.compareOperator) ||
            bool(pattern.compareOperator) != bool(pattern.compareInteger) ||
            (pattern.predicateMethod && pattern.compareOperator) ||
            (pattern.resultType && !qualified(*pattern.resultType)) ||
            (pattern.acquisitionFunction && !qualified(*pattern.acquisitionFunction)) ||
            (pattern.predicateMethod && !identifier(*pattern.predicateMethod)))
            return "invalid ErrorHandling.CustomPatterns entry";
    }
    for (const auto &pattern : c.resourcePatterns) {
        if (!qualified(pattern.resourceType) ||
            bool(pattern.operationFunction) == bool(pattern.operationMethod) ||
            (pattern.operationFunction &&
             (!qualified(*pattern.operationFunction) || !pattern.argumentIndex)) ||
            (pattern.operationMethod &&
             (!identifier(*pattern.operationMethod) || pattern.argumentIndex)))
            return "invalid RAII.CustomPatterns entry";
    }
    for (const auto &glob : c.exclusions) {
        if (glob.empty())
            return "invalid exclusion glob";
        if (auto parsed = llvm::GlobPattern::create(glob); !parsed) {
            llvm::consumeError(parsed.takeError());
            return "invalid exclusion glob";
        }
    }
    return {};
}
} // namespace

Config::Config() {
    rules.fill(true);
    for (auto rule : {Rule::Case, Rule::AfterBlock, Rule::AfterExpression,
                      Rule::AssignmentExclusive, Rule::CuddleGroup})
        rules[static_cast<std::size_t>(rule)] = false;
}

const char *ruleName(Rule rule) {
    return names.at(static_cast<std::size_t>(rule));
}
} // namespace wsl

namespace llvm::yaml {
template <class T> void mapConfigList(IO &io, const char *name, std::vector<T> &values) {
    if (io.outputting()) {
        io.mapRequired(name, values);
    } else {
        std::optional<std::vector<T>> supplied;
        io.mapOptional(name, supplied);
        if (supplied)
            values = std::move(*supplied);
    }
}

template <> struct ScalarEnumerationTraits<wsl::AssignmentMode> {
    static void enumeration(IO &io, wsl::AssignmentMode &mode) {
        using enum wsl::AssignmentMode;
        io.enumCase(mode, "Compatible", Compatible);
        io.enumCase(mode, "Related", Related);
        io.enumCase(mode, "Exclusive", Exclusive);
    }
};

template <> struct ScalarEnumerationTraits<wsl::CompareOperator> {
    static void enumeration(IO &io, wsl::CompareOperator &op) {
        using enum wsl::CompareOperator;
        io.enumCase(op, "eq", eq);
        io.enumCase(op, "ne", ne);
        io.enumCase(op, "lt", lt);
        io.enumCase(op, "le", le);
        io.enumCase(op, "gt", gt);
        io.enumCase(op, "ge", ge);
    }
};

template <> struct MappingTraits<wsl::ErrorPattern> {
    static void mapping(IO &io, wsl::ErrorPattern &p) {
        io.mapOptional("AcquisitionFunction", p.acquisitionFunction);
        io.mapOptional("ResultType", p.resultType);
        io.mapOptional("PredicateMethod", p.predicateMethod);
        io.mapOptional("CompareOperator", p.compareOperator);
        io.mapOptional("CompareInteger", p.compareInteger);
    }
};

template <> struct MappingTraits<wsl::ResourcePattern> {
    static void mapping(IO &io, wsl::ResourcePattern &p) {
        io.mapRequired("ResourceType", p.resourceType);
        io.mapOptional("OperationFunction", p.operationFunction);
        io.mapOptional("OperationMethod", p.operationMethod);
        io.mapOptional("ArgumentIndex", p.argumentIndex);
    }
};

template <unsigned Index> struct MappingTraits<wsl::Section<Index>> {
    static void mapping(IO &io, wsl::Section<Index> &section) {
        auto &c = section.config;
        if constexpr (Index == 0) {
            for (std::size_t i = 0; i < c.rules.size(); ++i)
                io.mapOptional(wsl::ruleName(static_cast<wsl::Rule>(i)), c.rules[i]);
        } else if constexpr (Index == 1) {
            io.mapOptional("MaxEmptyLines", c.maxEmptyLines);
            io.mapOptional("BranchMaxLines", c.branchMaxLines);
            io.mapOptional("CaseMaxLines", c.caseMaxLines);
        } else if constexpr (Index == 2) {
            io.mapOptional("CuddleMaxStatements", c.cuddleMaxStatements);
            io.mapOptional("AllowFirstInBlock", c.allowFirstInBlock);
            io.mapOptional("AllowWholeBlock", c.allowWholeBlock);
            io.mapOptional("AssignmentMode", c.assignmentMode);
        } else if constexpr (Index == 3) {
            mapConfigList(io, "ResultTypes", c.resultTypes);
            mapConfigList(io, "CustomPatterns", c.errorPatterns);
        } else if constexpr (Index == 4) {
            mapConfigList(io, "ResourceTypes", c.resourceTypes);
            mapConfigList(io, "CustomPatterns", c.resourcePatterns);
        } else if constexpr (Index == 5) {
            io.mapOptional("ProtectLineSensitiveCode", c.protectLineSensitiveCode);
            mapConfigList(io, "LineSensitiveAPIs", c.lineSensitiveAPIs);
            io.mapOptional("IncludeHeaders", c.includeHeaders);
            io.mapOptional("IncludeGenerated", c.includeGenerated);
            io.mapOptional("ReportSkippedRegions", c.reportSkippedRegions);
        } else {
            io.mapOptional("ExpandRanges", c.expandRanges);
            io.mapOptional("PreserveLineEndings", c.preserveLineEndings);
        }
    }
};

template <> struct MappingTraits<wsl::Document> {
    static void mapping(IO &io, wsl::Document &d) {
        io.mapOptional("Version", d.version);
        wsl::Section<0> rules{d.config};
        wsl::Section<1> whitespace{d.config};
        wsl::Section<2> grouping{d.config};
        wsl::Section<3> errors{d.config};
        wsl::Section<4> resources{d.config};
        wsl::Section<5> safety{d.config};
        wsl::Section<6> formatting{d.config};
        io.mapOptional("Rules", rules);
        io.mapOptional("Whitespace", whitespace);
        io.mapOptional("Grouping", grouping);
        io.mapOptional("ErrorHandling", errors);
        io.mapOptional("RAII", resources);
        io.mapOptional("Safety", safety);
        io.mapOptional("Formatting", formatting);
        mapConfigList(io, "Exclusions", d.config.exclusions);
    }
};
} // namespace llvm::yaml

namespace wsl {

llvm::Expected<Config> parseConfig(llvm::StringRef yaml, llvm::StringRef filename) {
    std::string diagnostics;
    auto invalid = [&] {
        return llvm::make_error<Failure>(Status::Configuration, filename.str(), 0, diagnostics);
    };
    llvm::SourceMgr locations;
    locations.setDiagHandler(logYaml, &diagnostics);
    llvm::yaml::Stream stream(yaml, locations, false);
    auto item = stream.begin();
    if (item != stream.end()) {
        auto *root = item->getRoot();
        if (root && !llvm::isa<llvm::yaml::NullNode>(root) &&
            !validateScalarTypes(root, {}, {}, stream))
            return invalid();
        if (++item != stream.end()) {
            diagnostics = "expected a single YAML document";
            return invalid();
        }
    }
    if (stream.failed())
        return invalid();
    llvm::yaml::Input input(yaml, nullptr, logYaml, &diagnostics);
    Document doc;
    if (input.setCurrentDocument()) {
        llvm::yaml::EmptyContext context;
        llvm::yaml::yamlize(input, doc, true, context);
    }
    if (input.error())
        return invalid();
    const auto error = validate(doc);
    if (!error.empty())
        return llvm::make_error<Failure>(Status::Configuration, filename.str(), 0, error);
    return std::move(doc.config);
}

llvm::Expected<Config> loadConfig(llvm::StringRef source, llvm::StringRef explicitPath) {
    namespace fs = std::filesystem;
    fs::path path = explicitPath.str();
    if (path.empty()) {
        std::error_code ec;
        auto dir = fs::absolute(fs::path(source.str()), ec).parent_path();
        if (ec)
            return llvm::createFileError(source, ec);
        while (!dir.empty()) {
            path = dir / ".clang-wsl";
            const bool exists = fs::exists(path, ec);
            if (ec)
                return llvm::createFileError(path.string(), ec);
            if (exists)
                break;
            path.clear();
            if (dir == dir.root_path())
                break;
            dir = dir.parent_path();
        }
    }
    if (path.empty())
        return Config{};
    auto buffer = llvm::MemoryBuffer::getFile(path.string());
    if (!buffer)
        return llvm::createFileError(path.string(), buffer.getError());
    return parseConfig((*buffer)->getBuffer(), path.string());
}

std::string dumpConfig(const Config &config) {
    std::string result;
    llvm::raw_string_ostream stream(result);
    llvm::yaml::Output out(stream);
    Document doc{config};
    out.setWriteDefaultValues(true);
    out << doc;
    return result;
}

} // namespace wsl
