#include "wsl/Ast.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/RecursiveASTVisitor.h"
#include "clang/AST/StmtCXX.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Lex/Lexer.h"
#include "llvm/Support/GlobPattern.h"

#include <algorithm>
#include <map>
#include <set>
#include <tuple>

namespace wsl {
namespace {
using namespace clang;

struct PathPart {
    const Decl *decl = nullptr;
    std::optional<std::int64_t> index;
    auto operator<=>(const PathPart &) const = default;
};

using Path = std::vector<PathPart>;

const Expr *transparent(const Expr *expr) {
    if (!expr)
        return nullptr;
    while (true) {
        expr = expr->IgnoreParenImpCasts();
        if (const auto *clean = dyn_cast<ExprWithCleanups>(expr))
            expr = clean->getSubExpr();
        else if (const auto *temporary = dyn_cast<MaterializeTemporaryExpr>(expr))
            expr = temporary->getSubExpr();
        else if (const auto *bind = dyn_cast<CXXBindTemporaryExpr>(expr))
            expr = bind->getSubExpr();
        else
            return expr;
    }
}

bool assignment(OverloadedOperatorKind op) {
    switch (op) {
    case OO_Equal:
    case OO_PlusEqual:
    case OO_MinusEqual:
    case OO_StarEqual:
    case OO_SlashEqual:
    case OO_PercentEqual:
    case OO_CaretEqual:
    case OO_AmpEqual:
    case OO_PipeEqual:
    case OO_LessLessEqual:
    case OO_GreaterGreaterEqual:
        return true;
    default:
        return false;
    }
}

std::string qualifiedName(const NamedDecl *decl) {
    if (!decl)
        return {};
    PrintingPolicy policy(decl->getASTContext().getLangOpts());
    policy.SuppressInlineNamespace = true;
    std::string spelling;
    llvm::raw_string_ostream out(spelling);
    decl->printQualifiedName(out, policy);
    return "::" + spelling;
}

struct Acquisition {
    StorageId storage;
    const ValueDecl *decl;
    const Expr *value;
};

struct Facts {
    Statement summary;
    std::vector<Acquisition> acquisitions;
    const Expr *condition = nullptr;
    const CallExpr *operation = nullptr;
};

class Collector : public RecursiveASTVisitor<Collector> {
  public:
    Collector(ASTContext &context, FileID file, Source source, const Config &config,
              const std::vector<PPMark> &marks)
        : context(context), sm(context.getSourceManager()), file(file), source(std::move(source)),
          config(config) {
        for (const auto &mark : marks)
            if (mark.macro && mark.file == file.getHashValue())
                macroRanges.push_back(mark.bytes);
        std::sort(macroRanges.begin(), macroRanges.end());
        std::vector<Extent> merged;
        for (const auto range : macroRanges) {
            if (!merged.empty() && range.begin <= merged.back().end)
                merged.back().end = std::max(merged.back().end, range.end);
            else
                merged.push_back(range);
        }
        macroRanges = std::move(merged);
        for (const auto &token : this->source.tokens) {
            if (token.kind == tok::comment)
                continue;
            const auto first = this->source.lineAt(token.bytes.begin);
            const auto last = this->source.lineAt(token.bytes.end - 1);
            for (std::size_t line = first; line <= last; ++line)
                if (tokenLines.empty() || tokenLines.back() < line)
                    tokenLines.push_back(line);
        }
        std::vector<Extent> intervals;
        for (const auto line : tokenLines) {
            if (!intervals.empty() && intervals.back().end == line)
                ++intervals.back().end;
            else
                intervals.push_back({line, line + 1});
        }
        tokenLineIntervals = std::make_shared<const std::vector<Extent>>(std::move(intervals));
    }

    bool TraverseCoroutineBodyStmt(CoroutineBodyStmt *body) {
        return TraverseStmt(body->getBody());
    }

    bool TraverseDecl(Decl *decl) {
        // Declarations from included system headers can still be resolved
        // from AST expressions without walking their definitions.
        if (decl && !isa<TranslationUnitDecl, NamespaceDecl, LinkageSpecDecl>(decl) &&
            decl->getLocation().isValid() && sm.isInSystemHeader(decl->getLocation()) &&
            sm.getFileID(sm.getExpansionLoc(decl->getLocation())) != file)
            return true;
        return RecursiveASTVisitor<Collector>::TraverseDecl(decl);
    }

    bool VisitCompoundStmt(CompoundStmt *stmt) {
        if (location(stmt->getLBracLoc()) && location(stmt->getRBracLoc()))
            blocks.push_back(stmt);
        return true;
    }

    bool VisitSwitchStmt(SwitchStmt *stmt) {
        if (const auto *body = dyn_cast_or_null<CompoundStmt>(stmt->getBody()))
            switchBodies.insert(body);
        return true;
    }

    bool VisitCallExpr(CallExpr *call) {
        if (!sensitive && config.protectLineSensitiveCode &&
            location(sm.getExpansionLoc(call->getBeginLoc())))
            sensitive = lineSensitiveCall(call);
        return true;
    }

    bool VisitSourceLocExpr(SourceLocExpr *builtin) {
        if (config.protectLineSensitiveCode && location(sm.getExpansionLoc(builtin->getBeginLoc())))
            sensitive |= lineSensitiveBuiltin(builtin);
        return true;
    }

    bool VisitCXXDefaultArgExpr(CXXDefaultArgExpr *arg) {
        if (!sensitive && config.protectLineSensitiveCode &&
            location(sm.getExpansionLoc(arg->getUsedLocation())))
            sensitive = lineSensitiveDefault(arg->getExpr());
        return true;
    }

    AstAnalysis finish();

  private:
    static bool lineSensitiveBuiltin(const SourceLocExpr *builtin) {
        return builtin->getIdentKind() == SourceLocIdentKind::Line ||
               builtin->getIdentKind() == SourceLocIdentKind::SourceLocStruct;
    }

    bool lineSensitiveCall(const CallExpr *call) const {
        const auto *callee = call->getDirectCallee();
        if (!callee || (config.lineSensitiveAPIs.empty() &&
                        (!callee->getIdentifier() || callee->getName() != "current")))
            return false;
        const auto name = qualifiedName(callee);
        return name == "::std::source_location::current" ||
               llvm::is_contained(config.lineSensitiveAPIs, name);
    }

    bool lineSensitiveDefault(const Stmt *stmt) {
        if (!stmt)
            return false;
        const auto [it, inserted] = defaults.try_emplace(stmt, false);
        if (!inserted)
            return it->second;
        if (const auto *call = dyn_cast<CallExpr>(stmt); call && lineSensitiveCall(call))
            return it->second = true;
        if (const auto *builtin = dyn_cast<SourceLocExpr>(stmt))
            return it->second = lineSensitiveBuiltin(builtin);
        if (const auto *nested = dyn_cast<CXXDefaultArgExpr>(stmt))
            return it->second = lineSensitiveDefault(nested->getExpr());
        return it->second = llvm::any_of(stmt->children(), [this](const Stmt *part) {
                   return lineSensitiveDefault(part);
               });
    }

    std::optional<std::size_t> location(SourceLocation loc) const {
        if (loc.isInvalid() || loc.isMacroID() || sm.getFileID(loc) != file)
            return {};
        return sm.getFileOffset(loc);
    }

    std::optional<Extent> extent(const Stmt *stmt, bool semicolon) const;
    Extent physicalLines(Extent extent) const;
    unsigned lineCount(Extent extent) const;
    void append(const Stmt *stmt, bool cases, std::vector<Facts> &facts);
    Facts summarize(const Stmt *stmt);
    void gather(const Stmt *stmt, Statement &facts);
    void gatherTarget(const Expr *expr, Statement &facts, bool read);
    void foldBody(const Stmt *stmt, StorageSet &set);
    std::optional<Path> path(const Expr *expr, bool receiver = false);
    std::optional<StorageId> identity(const Expr *expr, bool receiver = false);
    StorageId intern(Path key);
    StorageId intern(const ValueDecl *decl);
    void receiver(const Expr *expr, Statement &facts);
    bool errorRelated(const Facts &left, const Facts &right);
    bool resourceRelated(const Facts &left, const Facts &right);

    ASTContext &context;
    const SourceManager &sm;
    FileID file;
    Source source;
    const Config &config;
    std::vector<std::size_t> tokenLines;
    std::shared_ptr<const std::vector<Extent>> tokenLineIntervals;
    std::vector<Extent> macroRanges;
    std::vector<const CompoundStmt *> blocks;
    std::set<const CompoundStmt *> switchBodies;
    std::set<std::size_t> caseOffsets;
    std::map<Path, StorageId> paths;
    std::map<const Stmt *, Facts> summaries;
    std::map<const Stmt *, bool> defaults;
    bool sensitive = false;
};

StorageId Collector::intern(Path key) {
    return paths.try_emplace(std::move(key), static_cast<StorageId>(paths.size() + 1))
        .first->second;
}

StorageId Collector::intern(const ValueDecl *decl) {
    return intern(Path{{decl->getCanonicalDecl(), {}}});
}

std::optional<Path> Collector::path(const Expr *expr, bool receiver) {
    expr = transparent(expr);
    if (!expr)
        return {};
    if (const auto *ref = dyn_cast<DeclRefExpr>(expr)) {
        const auto *decl = ref->getDecl();
        if ((!isa<VarDecl, BindingDecl>(decl)) || (!receiver && decl->getType()->isReferenceType()))
            return {};
        return Path{{decl->getCanonicalDecl(), {}}};
    }
    if (const auto *self = dyn_cast<CXXThisExpr>(expr)) {
        if (const auto *record = self->getType()->getPointeeType()->getAsCXXRecordDecl())
            return Path{{record->getCanonicalDecl(), {}}};
    }
    if (const auto *member = dyn_cast<MemberExpr>(expr)) {
        if (!isa<FieldDecl>(member->getMemberDecl()) ||
            (!receiver &&
             ((member->isArrow() && !isa<CXXThisExpr>(transparent(member->getBase()))) ||
              member->getMemberDecl()->getType()->isReferenceType())))
            return {};
        if (auto base = path(member->getBase(), receiver)) {
            base->push_back({member->getMemberDecl()->getCanonicalDecl(), {}});
            return base;
        }
    }
    if (const auto *subscript = dyn_cast<ArraySubscriptExpr>(expr)) {
        const auto *base = transparent(subscript->getBase());
        if (!receiver && !base->getType()->isArrayType())
            return {};
        Expr::EvalResult value;
        if (subscript->getIdx()->EvaluateAsInt(value, context) &&
            value.Val.getInt().isSignedIntN(64))
            if (auto indexed = path(base, receiver)) {
                indexed->push_back({nullptr, value.Val.getInt().getSExtValue()});
                return indexed;
            }
    }
    return {};
}

std::optional<StorageId> Collector::identity(const Expr *expr, bool receiver) {
    if (auto key = path(expr, receiver))
        return intern(std::move(*key));
    return {};
}

void Collector::receiver(const Expr *expr, Statement &facts) {
    auto key = path(expr, true);
    if (!key)
        return;
    const auto symbol = intern(*key);
    facts.receivers.push_back(symbol);
    if (const auto *root = dyn_cast_or_null<VarDecl>(key->front().decl))
        if (root->hasLocalStorage())
            facts.localInputReceivers.push_back(symbol);
}

void Collector::gatherTarget(const Expr *expr, Statement &facts, bool read) {
    expr = transparent(expr);
    if (auto target = identity(expr)) {
        facts.writes.push_back(*target);
        if (read)
            facts.reads.push_back(*target);
        return;
    }
    // Address and index expressions can read storage even when the target is unknown.
    if (!isa_and_nonnull<DeclRefExpr>(expr))
        gather(expr, facts);
}

void Collector::gather(const Stmt *stmt, Statement &facts) {
    if (!stmt)
        return;
    if (const auto *expression = dyn_cast<Expr>(stmt))
        stmt = transparent(expression);
    if (const auto *lambda = dyn_cast<LambdaExpr>(stmt)) {
        for (const auto *capture : lambda->capture_inits())
            gather(capture, facts);
        return;
    }
    if (isa<UnaryExprOrTypeTraitExpr, CXXNoexceptExpr, RequiresExpr, TypeTraitExpr,
            CXXDefaultArgExpr, CXXDefaultInitExpr>(stmt))
        return;
    if (const auto *binary = dyn_cast<BinaryOperator>(stmt); binary && binary->isAssignmentOp()) {
        gatherTarget(binary->getLHS(), facts, binary->isCompoundAssignmentOp());
        gather(binary->getRHS(), facts);
        return;
    }
    if (const auto *unary = dyn_cast<UnaryOperator>(stmt);
        unary && unary->isIncrementDecrementOp()) {
        gatherTarget(unary->getSubExpr(), facts, true);
        return;
    }
    if (const auto *op = dyn_cast<CXXOperatorCallExpr>(stmt)) {
        const auto kind = op->getOperator();
        if (assignment(kind) || kind == OO_PlusPlus || kind == OO_MinusMinus) {
            gatherTarget(op->getArg(0), facts, kind != OO_Equal);
            for (unsigned index = 1; index < op->getNumArgs(); ++index)
                gather(op->getArg(index), facts);
            return;
        }
    }
    if (const auto *call = dyn_cast<CXXMemberCallExpr>(stmt))
        receiver(call->getImplicitObjectArgument(), facts);
    if (const auto *member = dyn_cast<MemberExpr>(stmt);
        member && isa<FieldDecl>(member->getMemberDecl()))
        receiver(member->getBase(), facts);
    if (const auto *expression = dyn_cast<Expr>(stmt)) {
        if (isa<DeclRefExpr, MemberExpr, ArraySubscriptExpr, CXXThisExpr>(expression)) {
            if (auto symbol = identity(expression)) {
                facts.reads.push_back(*symbol);
                return;
            }
        }
        if (const auto *suspend = dyn_cast<CoroutineSuspendExpr>(expression)) {
            gather(suspend->getOperand(), facts);
            return;
        }
        if (const auto *typeidExpr = dyn_cast<CXXTypeidExpr>(expression)) {
            if (typeidExpr->isPotentiallyEvaluated())
                gather(typeidExpr->getExprOperand(), facts);
            return;
        }
    }
    if (const auto *declarations = dyn_cast<DeclStmt>(stmt)) {
        for (const auto *decl : declarations->decls()) {
            const auto *variable = dyn_cast<VarDecl>(decl);
            if (!variable || variable->isImplicit())
                continue;
            if (const auto *decomposed = dyn_cast<DecompositionDecl>(variable)) {
                for (const auto *binding : decomposed->bindings())
                    facts.definitions.push_back(intern(binding));
            } else {
                facts.definitions.push_back(intern(variable));
            }
            gather(variable->getInit(), facts);
        }
        return;
    }
    for (const auto *child : stmt->children())
        gather(child, facts);
}

std::optional<Extent> Collector::extent(const Stmt *stmt, bool semicolon) const {
    const auto first = stmt->getBeginLoc();
    const auto last = stmt->getEndLoc();
    const bool macro = first.isMacroID() || last.isMacroID();
    auto range = macro ? sm.getExpansionRange(SourceRange(first, last))
                       : CharSourceRange::getTokenRange(first, last);
    auto begin = location(range.getBegin());
    auto end = location(range.isTokenRange() ? Lexer::getLocForEndOfToken(range.getEnd(), 0, sm,
                                                                          context.getLangOpts())
                                             : range.getEnd());
    if (!begin || !end || *begin >= *end)
        return {};
    if (semicolon) {
        const auto &tokens = source.tokens;
        const auto candidate = std::lower_bound(tokens.begin(), tokens.end(), *end,
                                                [](const SourceToken &token, std::size_t offset) {
                                                    return token.bytes.begin < offset;
                                                });
        auto next = candidate;
        while (next != tokens.end() && next->kind == tok::comment)
            ++next;
        // A semicolon already covered by the AST is the terminator, not the next null statement.
        const bool present = candidate != tokens.begin() && std::prev(candidate)->kind == tok::semi;
        if (!present && next != tokens.end() && next->kind == tok::semi)
            end = next->bytes.end;
    }
    return Extent{*begin, *end};
}

Extent Collector::physicalLines(Extent bytes) const {
    if (bytes.begin >= bytes.end)
        return {};
    auto first = std::lower_bound(source.tokens.begin(), source.tokens.end(), bytes.begin,
                                  [](const SourceToken &token, std::size_t offset) {
                                      return token.bytes.begin < offset;
                                  });
    while (first != source.tokens.end() && first->kind == tok::comment)
        ++first;
    if (first == source.tokens.end() || first->bytes.begin >= bytes.end)
        return {};
    auto end = std::lower_bound(first, source.tokens.end(), bytes.end,
                                [](const SourceToken &token, std::size_t offset) {
                                    return token.bytes.begin < offset;
                                });
    do {
        --end;
    } while (end != first && end->kind == tok::comment);
    return {source.lineAt(first->bytes.begin), source.lineAt(end->bytes.end - 1) + 1};
}

unsigned Collector::lineCount(Extent bytes) const {
    const auto lines = physicalLines(bytes);
    const auto lower = std::lower_bound(tokenLines.begin(), tokenLines.end(), lines.begin);
    const auto upper = std::lower_bound(lower, tokenLines.end(), lines.end);
    return static_cast<unsigned>(upper - lower);
}

namespace {
bool needsSemicolon(const Stmt *stmt) {
    if (const auto *branch = dyn_cast<IfStmt>(stmt))
        return needsSemicolon(branch->getElse() ? branch->getElse() : branch->getThen());
    if (const auto *loop = dyn_cast<WhileStmt>(stmt))
        return needsSemicolon(loop->getBody());
    if (const auto *loop = dyn_cast<ForStmt>(stmt))
        return needsSemicolon(loop->getBody());
    if (const auto *loop = dyn_cast<CXXForRangeStmt>(stmt))
        return needsSemicolon(loop->getBody());
    if (const auto *control = dyn_cast<SwitchStmt>(stmt))
        return needsSemicolon(control->getBody());
    if (const auto *attr = dyn_cast<AttributedStmt>(stmt))
        return needsSemicolon(attr->getSubStmt());
    if (const auto *label = dyn_cast<LabelStmt>(stmt))
        return needsSemicolon(label->getSubStmt());
    return isa<Expr, DoStmt, DeclStmt, ReturnStmt, CoreturnStmt, GotoStmt, IndirectGotoStmt,
               BreakStmt, ContinueStmt, NullStmt>(stmt);
}

struct OperandPair {
    const Expr *left;
    const Expr *right;
};

std::optional<OperandPair> assigned(const Expr *expression) {
    if (const auto *binary = dyn_cast<BinaryOperator>(expression);
        binary && binary->getOpcode() == BO_Assign)
        return OperandPair{binary->getLHS(), binary->getRHS()};
    if (const auto *op = dyn_cast<CXXOperatorCallExpr>(expression);
        op && op->getOperator() == OO_Equal && op->getNumArgs() == 2)
        return OperandPair{op->getArg(0), op->getArg(1)};
    return {};
}

const Stmt *firstStatement(const Stmt *body) {
    if (const auto *compound = dyn_cast_or_null<CompoundStmt>(body))
        return compound->body_empty() ? nullptr : compound->body_front();
    return body;
}

void addReferences(StorageSet &target, const Statement &from) {
    for (const auto *set : {&from.reads, &from.writes, &from.definitions})
        target.insert(target.end(), set->begin(), set->end());
}
} // namespace

Facts Collector::summarize(const Stmt *stmt) {
    if (auto found = summaries.find(stmt); found != summaries.end())
        return found->second;

    Facts facts;
    auto &s = facts.summary;
    s.file = source.id;
    s.macro = stmt->getBeginLoc().isMacroID() || stmt->getEndLoc().isMacroID();
    if (auto range = extent(stmt, needsSemicolon(stmt))) {
        s.bytes = *range;
        const auto mark = std::lower_bound(macroRanges.begin(), macroRanges.end(), range->begin,
                                           [](Extent before, std::size_t offset) {
                                               return before.end <= offset;
                                           });
        s.macro |= mark != macroRanges.end() && overlaps(*mark, *range);
    } else {
        s.unknown = true;
    }

    const Stmt *subject = stmt;
    while (const auto *attr = dyn_cast<AttributedStmt>(subject)) {
        if (llvm::any_of(attr->getAttrs(), [](const Attr *a) {
                return isa<FallThroughAttr>(a);
            })) {
            s.kind = Kind::Fallthrough;
            break;
        }
        subject = attr->getSubStmt();
    }
    const Stmt *body = nullptr;
    const Stmt *elseBody = nullptr;
    std::vector<const Stmt *> header;
    if (const auto *branch = dyn_cast<IfStmt>(subject)) {
        s.kind = Kind::If;
        header = {branch->getInit(), branch->getConditionVariableDeclStmt(), branch->getCond()};
        body = branch->getThen();
        elseBody = branch->getElse();
        facts.condition = branch->getCond();
    } else if (const auto *loop = dyn_cast<ForStmt>(subject)) {
        s.kind = Kind::Loop;
        header = {loop->getInit(), loop->getConditionVariableDeclStmt(), loop->getCond(),
                  loop->getInc()};
        body = loop->getBody();
    } else if (const auto *loop = dyn_cast<CXXForRangeStmt>(subject)) {
        s.kind = Kind::Loop;
        // The range expression is source-spelled. The lowered begin/end and
        // dereference operations do not describe source-level dependencies.
        header = {loop->getInit(), loop->getRangeInit()};
        body = loop->getBody();
        if (const auto *variable = loop->getLoopVariable())
            s.definitions.push_back(intern(variable));
    } else if (const auto *loop = dyn_cast<WhileStmt>(subject)) {
        s.kind = Kind::Loop;
        header = {loop->getConditionVariableDeclStmt(), loop->getCond()};
        body = loop->getBody();
    } else if (const auto *loop = dyn_cast<DoStmt>(subject)) {
        s.kind = Kind::Loop;
        header = {loop->getCond()};
        body = loop->getBody();
    } else if (const auto *sw = dyn_cast<SwitchStmt>(subject)) {
        s.kind = Kind::Switch;
        header = {sw->getInit(), sw->getConditionVariableDeclStmt(), sw->getCond()};
        body = sw->getBody();
    } else if (isa<CompoundStmt>(subject)) {
        s.kind = Kind::Compound;
    } else if (isa<CXXTryStmt>(subject)) {
        s.kind = Kind::Try;
    } else if (const auto *decls = dyn_cast<DeclStmt>(subject)) {
        s.kind = Kind::Type;
        for (const auto *decl : decls->decls()) {
            if (const auto *variable = dyn_cast<VarDecl>(decl)) {
                if (const auto *init = variable->getInit()) {
                    s.kind = Kind::Initialized;
                    s.dependent |= init->isInstantiationDependent();
                    if (!isa<DecompositionDecl>(variable) &&
                        !variable->getType()->isReferenceType())
                        facts.acquisitions.push_back({intern(variable), variable, init});
                } else if (s.kind != Kind::Initialized) {
                    s.kind = Kind::Uninitialized;
                }
            }
        }
        gather(subject, s);
    } else if (isa<CoreturnStmt>(subject)) {
        s.kind = Kind::CoReturn;
        gather(cast<CoreturnStmt>(subject)->getOperand(), s);
    } else if (isa<ReturnStmt, BreakStmt, ContinueStmt, GotoStmt, IndirectGotoStmt>(subject)) {
        s.kind = isa<ReturnStmt>(subject) ? Kind::Return : Kind::Branch;
        gather(subject, s);
    } else if (isa<NullStmt>(subject)) {
        if (s.kind != Kind::Fallthrough)
            s.kind = Kind::Empty;
    } else if (const auto *expr = dyn_cast<Expr>(subject)) {
        expr = transparent(expr);
        facts.operation = dyn_cast<CallExpr>(expr);
        s.dependent = expr->isInstantiationDependent();
        if (isa<CXXThrowExpr>(expr))
            s.kind = Kind::Throw;
        else if (isa<CoroutineSuspendExpr, DependentCoawaitExpr>(expr))
            s.kind = Kind::Coroutine;
        else if (const auto *binary = dyn_cast<BinaryOperator>(expr);
                 binary && binary->isAssignmentOp())
            s.kind = Kind::Assignment;
        else if (const auto *unary = dyn_cast<UnaryOperator>(expr);
                 unary && unary->isIncrementDecrementOp())
            s.kind = Kind::Increment;
        else if (const auto *op = dyn_cast<CXXOperatorCallExpr>(expr);
                 op && (assignment(op->getOperator()) || op->getOperator() == OO_PlusPlus ||
                        op->getOperator() == OO_MinusMinus))
            s.kind = assignment(op->getOperator()) ? Kind::Assignment : Kind::Increment;
        else
            s.kind = Kind::Expression;
        if (auto pair = assigned(expr)) {
            const auto *lhs = transparent(pair->left);
            if (const auto *ref = dyn_cast<DeclRefExpr>(lhs))
                if (auto symbol = identity(lhs))
                    facts.acquisitions.push_back({*symbol, ref->getDecl(), pair->right});
        }
        gather(expr, s);
        if (s.dependent && s.reads.empty() && s.writes.empty() && s.definitions.empty() &&
            s.receivers.empty())
            s.unknown = true;
    }

    if (body) {
        Statement references;
        for (const auto *part : header) {
            if (const auto *expr = dyn_cast_or_null<Expr>(part))
                s.dependent |= expr->isInstantiationDependent();
            gather(part, references);
        }
        addReferences(s.header, references);
        s.reads = std::move(references.reads);
        s.writes = std::move(references.writes);
        s.definitions.insert(s.definitions.end(), references.definitions.begin(),
                             references.definitions.end());
        s.receivers = std::move(references.receivers);
        s.localInputReceivers = std::move(references.localInputReceivers);
        if (const auto *first = firstStatement(body)) {
            while (const auto *label = dyn_cast<SwitchCase>(first))
                first = label->getSubStmt();
            while (const auto *label = dyn_cast<LabelStmt>(first))
                first = label->getSubStmt();
            if (first)
                addReferences(s.firstBody, summarize(first).summary);
        }
        if (config.allowWholeBlock) {
            foldBody(body, s.wholeBody);
            foldBody(elseBody, s.wholeBody);
        }
    }

    summaries.emplace(stmt, facts);
    return facts;
}

void Collector::foldBody(const Stmt *stmt, StorageSet &set) {
    if (!stmt)
        return;
    if (const auto *compound = dyn_cast<CompoundStmt>(stmt)) {
        for (const auto *child : compound->body())
            foldBody(child, set);
        return;
    }
    if (const auto *label = dyn_cast<SwitchCase>(stmt)) {
        foldBody(label->getSubStmt(), set);
        return;
    }
    if (const auto *label = dyn_cast<LabelStmt>(stmt)) {
        foldBody(label->getSubStmt(), set);
        return;
    }
    if (const auto *tryBlock = dyn_cast<CXXTryStmt>(stmt)) {
        foldBody(tryBlock->getTryBlock(), set);
        for (unsigned index = 0; index < tryBlock->getNumHandlers(); ++index)
            foldBody(tryBlock->getHandler(index)->getHandlerBlock(), set);
        return;
    }
    const auto body = summarize(stmt).summary;
    addReferences(set, body);
    set.insert(set.end(), body.wholeBody.begin(), body.wholeBody.end());
}

void Collector::append(const Stmt *stmt, bool cases, std::vector<Facts> &facts) {
    while (stmt) {
        SourceLocation colon;
        const Stmt *next = nullptr;
        bool caseLabel = false;
        if (const auto *label = dyn_cast<LabelStmt>(stmt)) {
            const auto token =
                Lexer::findNextToken(label->getIdentLoc(), sm, context.getLangOpts());
            if (token && token->is(tok::colon))
                colon = token->getLocation();
            next = label->getSubStmt();
        } else if (cases) {
            if (const auto *label = dyn_cast<SwitchCase>(stmt)) {
                colon = label->getColonLoc();
                next = label->getSubStmt();
                caseLabel = true;
            }
        }
        if (!next) {
            facts.push_back(summarize(stmt));
            return;
        }
        Facts label;
        label.summary.file = source.id;
        label.summary.kind = Kind::Label;
        auto begin = location(stmt->getBeginLoc());
        auto end = location(Lexer::getLocForEndOfToken(colon, 0, sm, context.getLangOpts()));
        if (begin && end)
            label.summary.bytes = {*begin, *end};
        else
            label.summary.unknown = true;
        facts.push_back(std::move(label));
        // Store case identity independently of the expression (default has none).
        if (caseLabel)
            caseOffsets.insert(facts.back().summary.bytes.begin);
        stmt = next;
    }
}

namespace {
std::string typeName(QualType type) {
    type = type.getNonReferenceType().getCanonicalType();
    if (const auto *record = type->getAsCXXRecordDecl()) {
        if (const auto *specialization = dyn_cast<ClassTemplateSpecializationDecl>(record))
            return qualifiedName(specialization->getSpecializedTemplate());
        return qualifiedName(record);
    }
    return {};
}

std::string acquisitionFunction(const Expr *expr) {
    if (const auto *call = dyn_cast_or_null<CallExpr>(transparent(expr)))
        return qualifiedName(call->getDirectCallee());
    return {};
}

struct Predicate {
    const Expr *subject = nullptr;
    const Expr *literal = nullptr;
    std::optional<CompareOperator> compare;
    std::string method;
};

Predicate predicate(const Expr *expression) {
    expression = transparent(expression);
    if (!expression)
        return {};
    if (const auto *negated = dyn_cast<UnaryOperator>(expression);
        negated && negated->getOpcode() == UO_LNot)
        expression = transparent(negated->getSubExpr());
    if (const auto *call = dyn_cast<CXXMemberCallExpr>(expression)) {
        const auto *method = call->getMethodDecl();
        if (!method || call->getNumArgs() != 0)
            return {};
        if (const auto *conversion = dyn_cast<CXXConversionDecl>(method);
            conversion && conversion->getConversionType()->isBooleanType())
            return {call->getImplicitObjectArgument()};
        if (const auto *name = method->getIdentifier())
            return {call->getImplicitObjectArgument(), nullptr, {}, name->getName().str()};
        return {};
    }
    std::optional<CompareOperator> op;
    const Expr *lhs = nullptr;
    const Expr *rhs = nullptr;
    if (const auto *cmp = dyn_cast<BinaryOperator>(expression)) {
        lhs = cmp->getLHS();
        rhs = cmp->getRHS();
        switch (cmp->getOpcode()) {
        case BO_EQ:
            op = CompareOperator::eq;
            break;
        case BO_NE:
            op = CompareOperator::ne;
            break;
        case BO_LT:
            op = CompareOperator::lt;
            break;
        case BO_LE:
            op = CompareOperator::le;
            break;
        case BO_GT:
            op = CompareOperator::gt;
            break;
        case BO_GE:
            op = CompareOperator::ge;
            break;
        default:
            break;
        }
    } else if (const auto *cmp = dyn_cast<CXXOperatorCallExpr>(expression);
               cmp && cmp->getNumArgs() == 2) {
        lhs = cmp->getArg(0);
        rhs = cmp->getArg(1);
        switch (cmp->getOperator()) {
        case OO_EqualEqual:
            op = CompareOperator::eq;
            break;
        case OO_ExclaimEqual:
            op = CompareOperator::ne;
            break;
        case OO_Less:
            op = CompareOperator::lt;
            break;
        case OO_LessEqual:
            op = CompareOperator::le;
            break;
        case OO_Greater:
            op = CompareOperator::gt;
            break;
        case OO_GreaterEqual:
            op = CompareOperator::ge;
            break;
        default:
            break;
        }
    }
    return op ? Predicate{lhs, rhs, op, {}} : Predicate{expression};
}
} // namespace

bool Collector::errorRelated(const Facts &left, const Facts &right) {
    if (left.acquisitions.empty() || !right.condition)
        return false;
    const auto test = predicate(right.condition);
    auto symbol = identity(test.subject);
    bool reverse = false;
    if (!symbol && test.literal) {
        symbol = identity(test.literal);
        reverse = true;
    }
    if (!symbol)
        return false;
    const auto *literal = reverse ? test.subject : test.literal;
    auto compare = test.compare;
    if (reverse && compare) {
        switch (*compare) {
        case CompareOperator::lt:
            compare = CompareOperator::gt;
            break;
        case CompareOperator::le:
            compare = CompareOperator::ge;
            break;
        case CompareOperator::gt:
            compare = CompareOperator::lt;
            break;
        case CompareOperator::ge:
            compare = CompareOperator::le;
            break;
        default:
            break;
        }
    }
    for (const auto &acquisition : left.acquisitions) {
        if (acquisition.storage != *symbol)
            continue;
        const auto type = acquisition.decl->getType();
        const auto name = typeName(type);
        const bool recognized = llvm::is_contained(config.resultTypes, name);
        const bool pointer =
            type->isPointerType() || name == "::std::unique_ptr" || name == "::std::shared_ptr";
        if (recognized || type->isPointerType()) {
            if (!compare && test.method.empty())
                return true;
            if (test.method == "has_value" &&
                (name == "::std::optional" || name == "::std::expected"))
                return true;
            if (pointer && literal &&
                (compare == CompareOperator::eq || compare == CompareOperator::ne) &&
                literal->isNullPointerConstant(context, Expr::NPC_ValueDependentIsNotNull))
                return true;
        }
        for (const auto &custom : config.errorPatterns) {
            if ((custom.resultType && *custom.resultType != name) ||
                (custom.acquisitionFunction &&
                 *custom.acquisitionFunction != acquisitionFunction(acquisition.value)))
                continue;
            if (custom.predicateMethod && *custom.predicateMethod == test.method)
                return true;
            if (custom.compareOperator == compare && compare && literal) {
                const auto *value = transparent(literal);
                const auto *minus = dyn_cast<UnaryOperator>(value);
                const bool negative = minus && minus->getOpcode() == UO_Minus;
                if (negative)
                    value = transparent(minus->getSubExpr());
                if (isa<IntegerLiteral>(value)) {
                    Expr::EvalResult result;
                    if (literal->EvaluateAsInt(result, context) &&
                        result.Val.getInt().isSignedIntN(64) &&
                        result.Val.getInt().getSExtValue() == *custom.compareInteger)
                        return true;
                }
            }
        }
    }
    return false;
}

bool Collector::resourceRelated(const Facts &left, const Facts &right) {
    for (const auto &acquisition : left.acquisitions) {
        const auto name = typeName(acquisition.decl->getType());
        if (llvm::is_contained(config.resourceTypes, name)) {
            for (const auto *set : {&right.summary.reads, &right.summary.writes,
                                    &right.summary.receivers, &right.summary.header})
                if (llvm::is_contained(*set, acquisition.storage))
                    return true;
        }
        if (!right.operation)
            continue;
        for (const auto &pattern : config.resourcePatterns) {
            if (name != pattern.resourceType)
                continue;
            const Expr *operand = nullptr;
            if (const auto *call = dyn_cast<CXXMemberCallExpr>(right.operation);
                pattern.operationMethod && call && call->getMethodDecl() &&
                call->getMethodDecl()->getIdentifier() &&
                call->getMethodDecl()->getName() == *pattern.operationMethod)
                operand = call->getImplicitObjectArgument();
            if (pattern.operationFunction && pattern.argumentIndex &&
                *pattern.argumentIndex < right.operation->getNumArgs() &&
                qualifiedName(right.operation->getDirectCallee()) == *pattern.operationFunction)
                operand = right.operation->getArg(*pattern.argumentIndex);
            if (auto actual = identity(operand, true)) {
                if (*actual == acquisition.storage)
                    return true;
                const auto *init =
                    dyn_cast_or_null<CXXConstructExpr>(transparent(acquisition.value));
                if (init && init->getNumArgs() == 1 && actual == identity(init->getArg(0), true))
                    return true;
            }
        }
    }
    return false;
}

AstAnalysis Collector::finish() {
    if (sensitive) {
        source.protection.push_back({0, source.text.size()});
        source.normalizeProtection();
    }
    AnalysisInput input;
    std::map<Extent, const CompoundStmt *> representatives;
    for (const auto *compound : blocks) {
        const auto open = *location(compound->getLBracLoc());
        const auto close = *location(compound->getRBracLoc());
        const auto [it, inserted] = representatives.try_emplace({open, close}, compound);
        if (!inserted && it->second != compound)
            it->second = nullptr;
    }
    for (const auto &[braces, compound] : representatives) {
        if (!compound)
            continue;
        const auto close = braces.end;
        const auto openEnd = location(
            Lexer::getLocForEndOfToken(compound->getLBracLoc(), 0, sm, context.getLangOpts()));
        if (!openEnd || *openEnd > close)
            continue;
        const bool cases = switchBodies.contains(compound);
        std::vector<Facts> facts;
        for (const auto *stmt : compound->body())
            append(stmt, cases, facts);
        if (facts.empty())
            continue;
        Block block;
        block.tokenLineCount = lineCount({*openEnd, close});
        auto previous = *openEnd;
        std::optional<std::size_t> segmentStart;
        bool valid = true;
        for (std::size_t index = 0; index < facts.size(); ++index) {
            auto &summary = facts[index].summary;
            const auto bytes = summary.bytes;
            if (bytes.begin < previous || bytes.begin >= bytes.end || bytes.end > close) {
                valid = false;
                break;
            }
            auto boundary = source.boundary({previous, bytes.begin});
            if (index != 0) {
                const auto &left = facts[index - 1].summary;
                const auto lineStart = source.lineStarts[source.lineAt(previous)];
                if (boundary.sameLine && lineStart <= left.bytes.begin) {
                    const auto indentation =
                        llvm::StringRef(source.text).slice(lineStart, left.bytes.begin);
                    if (indentation.find_first_not_of(" \t") == llvm::StringRef::npos)
                        boundary.inlineIndent = indentation.size();
                }
                boundary.errorCheck = errorRelated(facts[index - 1], facts[index]);
                boundary.resourceUse = resourceRelated(facts[index - 1], facts[index]);
                if (left.kind == Kind::Label)
                    boundary.protectedGap = true;
            }
            if (cases && summary.kind == Kind::Label && caseOffsets.contains(bytes.begin)) {
                if (index != 0 && facts[index - 1].summary.kind == Kind::Label)
                    boundary.stackedCaseLabels = true;
                boundary.precedingCaseLines =
                    segmentStart ? lineCount({*segmentStart, bytes.begin}) : 0;
                segmentStart = bytes.end;
            }
            const auto physical = physicalLines(bytes);
            const auto &intervals = *tokenLineIntervals;
            const auto lower = std::lower_bound(intervals.begin(), intervals.end(), physical.begin,
                                                [](Extent previous, std::size_t line) {
                                                    return previous.end <= line;
                                                });
            const auto upper = std::lower_bound(lower, intervals.end(), physical.end,
                                                [](Extent next, std::size_t line) {
                                                    return next.begin < line;
                                                });
            summary.tokenLines = {tokenLineIntervals,
                                  {static_cast<std::size_t>(lower - intervals.begin()),
                                   static_cast<std::size_t>(upper - intervals.begin())},
                                  physical};
            block.boundaries.push_back(boundary);
            block.statements.push_back(std::move(summary));
            previous = bytes.end;
        }
        if (valid) {
            block.boundaries.push_back(source.boundary({previous, close}));
            input.blocks.push_back(std::move(block));
        }
    }
    std::vector<const Path *> byId(paths.size());
    for (const auto &[path, id] : paths)
        byId[id - 1] = &path;
    std::map<const Decl *, DeclId> declarations;
    const auto declare = [&](const Decl *decl) {
        return declarations.try_emplace(decl, static_cast<DeclId>(declarations.size() + 1))
            .first->second;
    };
    input.storagePaths.reserve(byId.size());
    for (const auto *key : byId) {
        const auto *root = key->front().decl;
        StoragePath storage{declare(root), isa<CXXRecordDecl>(root), {}};
        for (const auto &part : llvm::drop_begin(*key)) {
            if (part.decl)
                storage.components.emplace_back(declare(part.decl));
            else
                storage.components.emplace_back(*part.index);
        }
        input.storagePaths.push_back(std::move(storage));
    }
    return {std::move(source), std::move(input)};
}

} // namespace

llvm::Expected<AstAnalysis> collectAst(clang::ASTContext &context, clang::FileID file,
                                       llvm::StringRef path, const Config &config,
                                       const std::vector<PPMark> &marks) {
    const auto &sm = context.getSourceManager();
    bool invalid = false;
    const auto text = sm.getBufferData(file, &invalid);
    if (invalid)
        return llvm::createStringError("%s: cannot read source buffer", path.str().c_str());
    auto source = inventory(file.getHashValue(), path, text, context.getLangOpts(), config);
    if (sm.isInSystemHeader(sm.getLocForStartOfFile(file)))
        source.protection.push_back({0, text.size()});
    auto normalizedPath = path.str();
    std::replace(normalizedPath.begin(), normalizedPath.end(), '\\', '/');
    for (const auto &glob : config.exclusions) {
        auto matcher = llvm::GlobPattern::create(glob);
        if (!matcher)
            return matcher.takeError();
        llvm::StringRef remaining = normalizedPath;
        while (!remaining.empty()) {
            if (matcher->match(remaining)) {
                source.protection.push_back({0, text.size()});
                break;
            }
            const auto next = remaining.find('/');
            if (next == llvm::StringRef::npos)
                break;
            remaining = remaining.drop_front(next + 1);
        }
    }
    for (const auto &mark : marks)
        if (mark.file == file.getHashValue())
            source.protection.push_back(mark.lineSensitive && config.protectLineSensitiveCode
                                            ? Extent{0, text.size()}
                                            : mark.bytes);
    source.normalizeProtection();
    Collector collector(context, file, std::move(source), config, marks);
    collector.TraverseDecl(context.getTranslationUnitDecl());
    return collector.finish();
}
} // namespace wsl
