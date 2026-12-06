#include "wsl/Ast.h"
#include "wsl/Rewrite.h"

#include "clang-tidy/ClangTidyCheck.h"
#include "clang-tidy/ClangTidyModule.h"
#include "clang/AST/ASTContext.h"
#include "clang/ASTMatchers/ASTMatchers.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Lex/Preprocessor.h"
#include "llvm/Config/llvm-config.h"

#if LLVM_VERSION_MAJOR == 21
#include "clang-tidy/ClangTidyModuleRegistry.h"
#endif

#include <filesystem>
#include <map>
#include <set>

namespace wsl {
namespace {
using namespace clang;
using namespace clang::tidy;
using namespace clang::ast_matchers;

class StyleCheck final : public ClangTidyCheck {
  public:
    StyleCheck(StringRef name, ClangTidyContext *context)
        : ClangTidyCheck(name, context), configFile(Options.get("ConfigFile", "")) {
    }

    void storeOptions(ClangTidyOptions::OptionMap &options) override {
        Options.store(options, "ConfigFile", configFile);
    }

    void registerPPCallbacks(const SourceManager &sources, Preprocessor *pp,
                             Preprocessor *) override {
        pp->addPPCallbacks(collectProtection(sources, pp->getLangOpts(), marks));
    }

    void registerMatchers(MatchFinder *finder) override {
        finder->addMatcher(translationUnitDecl().bind("tu"), this);
        finder->addMatcher(traverse(TK_IgnoreUnlessSpelledInSource, compoundStmt().bind("block")),
                           this);
    }

    void check(const MatchFinder::MatchResult &result) override {
        context = result.Context;
        const auto *compound = result.Nodes.getNodeAs<CompoundStmt>("block");
        if (!compound)
            return;
        const auto loc = compound->getLBracLoc();
        if (loc.isFileID())
            files.insert(result.SourceManager->getFileID(loc));
    }

    void onEndOfTranslationUnit() override {
        if (!context || context->getDiagnostics().hasErrorOccurred())
            return;
        const auto &sources = context->getSourceManager();
        const auto main = sources.getMainFileID();
        const auto mainPath = name(sources, main);
        auto cfg = config(mainPath);
        if (!cfg) {
            configurationDiag("%0", DiagnosticIDs::Error) << llvm::toString(cfg.takeError());
            return;
        }
        if (cfg->enabled(Rule::CuddleLimit) && cfg->cuddleMaxStatements == 0 &&
            cfg->enabled(Rule::ErrorCheck))
            configurationDiag("CuddleMaxStatements=0 overrides ErrorCheck cuddling");

        std::multimap<std::string, FileID> ordered;
        for (const auto file : files) {
            if (file != main && !cfg->includeHeaders)
                continue;
            if (sources.isInSystemHeader(sources.getLocForStartOfFile(file)))
                continue;
            ordered.emplace(name(sources, file), file);
        }
        for (const auto &[path, file] : ordered) {
            if (ordered.count(path) != 1)
                continue;
            if (file == main) {
                diagnoseFile(file, path, *cfg);
                continue;
            }
            auto headerConfig = config(path);
            if (!headerConfig)
                configurationDiag("%0", DiagnosticIDs::Error)
                    << llvm::toString(headerConfig.takeError());
            else
                diagnoseFile(file, path, *headerConfig);
        }
    }

  private:
    static std::string name(const SourceManager &sources, FileID file) {
        if (auto entry = sources.getFileEntryRefForID(file)) {
            const auto real = entry->getFileEntry().tryGetRealPathName();
            return real.empty() ? entry->getName().str() : real.str();
        }
        return sources.getBufferName(sources.getLocForStartOfFile(file)).str();
    }

    llvm::Expected<Config> config(StringRef path) const {
        const auto explicitPath = std::filesystem::path(path.str()).parent_path() / configFile;
        return loadConfig(path, configFile.empty() ? std::string{} : explicitPath.string());
    }

    void diagnoseFile(FileID file, StringRef path, const Config &cfg) {
        if (auto error = emitFixes(file, path, cfg))
            configurationDiag("%0") << llvm::toString(std::move(error));
    }

    llvm::Error emitFixes(FileID file, StringRef path, const Config &cfg) {
        auto ast = collectAst(*context, file, path, cfg, marks);
        if (!ast)
            return ast.takeError();
        if (cfg.reportSkippedRegions && !ast->source.protection.empty())
            diag(context->getSourceManager().getLocForStartOfFile(file),
                 "protected source intervals were excluded from edits", DiagnosticIDs::Remark);
        auto analysis = analyze(ast->input, cfg);
        if (!analysis)
            return analysis.takeError();
        auto decisions = plan(*analysis, cfg);
        if (!decisions)
            return decisions.takeError();
        auto edits = buildEdits(ast->source, *decisions);
        if (!edits)
            return edits.takeError();
        auto output = tooling::applyAllReplacements(ast->source.text, *edits);
        if (!output)
            return output.takeError();
        if (auto error = validateTokens(ast->source, *output, context->getLangOpts()))
            return error;

        const auto start = context->getSourceManager().getLocForStartOfFile(file);
        std::map<Extent, const Decision *> explanations;
        for (const auto &decision : *decisions)
            if (decision.action != Action::Protected && decision.action != Action::Preserve)
                explanations.try_emplace(decision.boundary.gap, &decision);
        for (const auto &edit : *edits) {
            const auto begin = start.getLocWithOffset(edit.getOffset());
            const auto end = begin.getLocWithOffset(edit.getLength());
            const auto &reason =
                *explanations.at({edit.getOffset(), edit.getOffset() + edit.getLength()});
            diag(end, "%0: found %1 empty line(s), expected %2 (%3)")
                << ruleName(reason.rule) << reason.boundary.emptyLines << reason.expectedEmptyLines
                << reason.reason
                << FixItHint::CreateReplacement(CharSourceRange::getCharRange(begin, end),
                                                edit.getReplacementText());
        }
        return llvm::Error::success();
    }

    std::string configFile;
    ASTContext *context = nullptr;
    std::set<FileID> files;
    std::vector<PPMark> marks;
};

class Module final : public ClangTidyModule {
  public:
    void addCheckFactories(ClangTidyCheckFactories &factories) override {
        factories.registerCheck<StyleCheck>("wsl-style");
    }
};

ClangTidyModuleRegistry::Add<Module> registration("clang-wsl", "Semantic vertical whitespace");
} // namespace
} // namespace wsl
