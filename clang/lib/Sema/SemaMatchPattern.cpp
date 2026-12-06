//===--- SemaMatchPattern.cpp - Semantic Analysis for Patterns ------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Implements semantic analysis for C++ patterns.
///
//===----------------------------------------------------------------------===//

#include "CheckExprLifetime.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/MangleNumberingContext.h"
#include "clang/AST/MatchPattern.h"
#include "clang/AST/Metafunction.h"
#include "clang/Analysis/Analyses/ReachableCode.h"
#include "clang/Analysis/CFG.h"
#include "clang/Basic/DiagnosticParse.h"
#include "clang/Lex/Preprocessor.h"
#include "clang/Sema/EnterExpressionEvaluationContext.h"
#include "clang/Sema/Initialization.h"
#include "clang/Sema/SemaInternal.h"
#include "clang/Sema/SemaObjC.h"
#include "clang/Sema/Template.h"
#include "clang/Sema/TemplateDeduction.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/FoldingSet.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/SmallPtrSet.h"

using namespace clang;
using namespace sema;
using MatchPatternCheckResult = Sema::MatchPatternCheckResult;
using ProjectionOperation = Sema::MatchProjectionCache::Operation;
using ProjectionKey = Sema::MatchProjectionCache::Key;

Sema::MatchDeclContextRAII::MatchDeclContextRAII(Sema &S, SourceLocation Loc,
                                                 Scope *ParsingScope) {
  DeclContext *DC = S.CurContext->getRedeclContext();
  if (DC->isLocalContext())
    return;

  auto [MCtx, ManglingContextDecl] =
      S.getCurrentMangleNumberContext(S.CurContext);
  if (!MCtx)
    MCtx = &S.Context.getManglingNumberContext(S.CurContext);
  auto *MatchContext =
      MatchScopeDecl::Create(S.Context, S.CurContext, Loc,
                             dyn_cast_or_null<NamedDecl>(ManglingContextDecl),
                             MCtx->getNextMatchIndex());
  SavedContext.emplace(S, MatchContext, /*NewThisContext=*/false);
  if (ParsingScope)
    ParsingScope->setEntity(MatchContext);
}

void Sema::MatchTemplateRegionRAII::enter(SourceLocation Loc,
                                          MatchPattern *Pattern) {
  if (Region) {
    // Later conditions already declare their bindings in this region.
    reenter();
    return;
  }
  if (!Pattern->requiresTemplateRegion())
    return;
  Region = MatchTemplateRegionDecl::Create(S.Context, S.CurContext, Loc);
  S.CurContext->addDecl(Region);

  auto MoveDeclaration = [&](Decl *D) {
    DeclContext *OldContext = D->getDeclContext();
    if (OldContext == Region)
      return;
    if (OldContext->containsDecl(D))
      OldContext->removeDecl(D);
    D->setDeclContext(Region);
    D->setLexicalDeclContext(Region);
    Region->addDecl(D);
  };
  auto MovePatternDeclarations = [&](auto &&Self, MatchPattern *P) -> void {
    if (auto *Declaration = dyn_cast<DeclarationPattern>(P)) {
      VarDecl *D = Declaration->getDeclaration();
      MoveDeclaration(D);
      if (auto *Decomposition = dyn_cast<DecompositionDecl>(D)) {
        for (BindingDecl *Binding : Decomposition->all_source_bindings()) {
          MoveDeclaration(Binding);
          if (Binding->isParameterPack() && Binding->getBinding())
            for (BindingDecl *Expanded : Binding->getBindingPackDecls())
              MoveDeclaration(Expanded);
          if (DecompositionDecl *Nested = Binding->getNestedDecomposition())
            MoveDeclaration(Nested);
        }
      }
    }
    if (auto *Or = dyn_cast<OrPattern>(P))
      for (ValueDecl *Binding : Or->bindings())
        MoveDeclaration(Binding);
    for (MatchPattern *Child : P->children())
      Self(Self, Child);
  };
  MovePatternDeclarations(MovePatternDeclarations, Pattern);
  reenter();
}

bool Sema::MatchAlternativeSelectionPlan::isRequired(
    const MatchPattern *Pattern) {
  auto RequiresSelection = [](const MatchPattern *Current, bool InOrPattern,
                              auto &Recurse) -> bool {
    if (InOrPattern && isa<DeclarationPattern, TypePattern>(Current))
      return true;
    if (const auto *Alternative = dyn_cast<AlternativePattern>(Current))
      if (Alternative->getAlternativeKind() == AlternativePattern::Generic ||
          Alternative->isTypeSelected() ||
          Alternative->isTypeConstraintSelected())
        return true;
    InOrPattern |= isa<OrPattern>(Current);
    return llvm::any_of(Current->children(), [&](const MatchPattern *Child) {
      return Recurse(Child, InOrPattern, Recurse);
    });
  };
  return RequiresSelection(Pattern, false, RequiresSelection);
}

bool Sema::MatchPatternCheckingContext::needsCaseInstantiation(
    const Expr *Subject, const MatchPattern *Pattern) const {
  return hasDeferredPatterns(Pattern) ||
         (Subject->isTypeDependent() &&
          MatchAlternativeSelectionPlan::isRequired(Pattern));
}

std::optional<unsigned> Sema::MatchPatternCheckingContext::selectAlternative(
    ArrayRef<unsigned> Alternatives) {
  assert(!isDeferring() && "source checking does not consume choices");
  assert(!Alternatives.empty() && "cannot select from an empty candidate set");
  unsigned Selected = Alternatives.front();
  if (NextPlannedAlternativeSelection < PlannedAlternativeSelections.size())
    Selected = PlannedAlternativeSelections[NextPlannedAlternativeSelection++];
  if (!llvm::is_contained(Alternatives, Selected))
    return std::nullopt;
  AlternativeChoices.push_back(
      {SmallVector<unsigned, 4>(Alternatives), Selected});
  return Selected;
}

void Sema::MatchAlternativeSelectionPlan::beginCandidate(
    MatchPatternCheckingContext &CheckingContext,
    bool IsExpandingCandidate) const {
  CheckingContext.AlternativeChoices.clear();
  CheckingContext.PlannedAlternativeSelections = Selections;
  CheckingContext.NextPlannedAlternativeSelection = 0;
  CheckingContext.CurrentProjectionPath.clear();
  CheckingContext.CurrentDiscriminatorPath.clear();
  CheckingContext.CheckingMode =
      IsExpandingCandidate ? MatchPatternCheckingContext::Mode::Candidate
                           : MatchPatternCheckingContext::Mode::Complete;
  CheckingContext.CandidateUsefulness = {};
}

Sema::MatchPatternCheckingTransaction::MatchPatternCheckingTransaction(
    MatchPatternCheckingContext *CheckingContext, MatchPatternState *State)
    : CheckingContext(CheckingContext), State(State),
      InfoCount(State ? State->Infos.size() : 0),
      ProjectionCount(
          CheckingContext ? CheckingContext->Projections.Entries.size() : 0),
      ChoiceCount(CheckingContext ? CheckingContext->AlternativeChoices.size()
                                  : 0),
      PlannedSelection(CheckingContext
                           ? CheckingContext->NextPlannedAlternativeSelection
                           : 0) {}

Sema::MatchPatternCheckingTransaction::~MatchPatternCheckingTransaction() {
  if (Committed)
    return;
  if (State)
    State->Infos.resize(InfoCount);
  if (!CheckingContext)
    return;
  CheckingContext->Projections.Entries.resize(ProjectionCount);
  if (!ChoicesCommitted) {
    CheckingContext->AlternativeChoices.resize(ChoiceCount);
    CheckingContext->NextPlannedAlternativeSelection = PlannedSelection;
  }
}

bool Sema::MatchAlternativeSelectionPlan::advance(
    const MatchPatternCheckingContext &CheckingContext) {
  SawAlternativeChoice |= !CheckingContext.AlternativeChoices.empty();
  SmallVector<unsigned, 4> NextSelections;
  for (unsigned I = CheckingContext.AlternativeChoices.size(); I-- > 0;) {
    const auto &Choice = CheckingContext.AlternativeChoices[I];
    auto Selected = llvm::find(Choice.Alternatives, Choice.Selected);
    assert(Selected != Choice.Alternatives.end() &&
           "selected alternative is not a candidate");
    if (std::next(Selected) == Choice.Alternatives.end())
      continue;
    for (unsigned J = 0; J < I; ++J)
      NextSelections.push_back(CheckingContext.AlternativeChoices[J].Selected);
    NextSelections.push_back(*std::next(Selected));
    Selections = std::move(NextSelections);
    return true;
  }
  return false;
}

static void
collectPatternBindings(MatchPattern *Pattern,
                       llvm::SmallPtrSetImpl<const ValueDecl *> &Bindings) {
  if (auto *Declaration = dyn_cast<DeclarationPattern>(Pattern)) {
    VarDecl *Variable = Declaration->getDeclaration();
    Bindings.insert(Variable);
    if (auto *Decomposition = dyn_cast<DecompositionDecl>(Variable))
      for (BindingDecl *Binding : Decomposition->leaf_bindings())
        Bindings.insert(Binding);
  }

  if (auto *Alternative = dyn_cast<AlternativePattern>(Pattern))
    if (MatchPattern *Selector = Alternative->getSelector())
      collectPatternBindings(Selector, Bindings);

  for (MatchPattern *Child : Pattern->children())
    collectPatternBindings(Child, Bindings);
}

static bool checkPatternBindingReferences(
    Sema &S, MatchPattern *Pattern,
    const llvm::SmallPtrSetImpl<const ValueDecl *> &Bindings) {
  bool Invalid = false;
  SmallVector<Stmt *, 16> Worklist;
  if (auto *Expression = dyn_cast<ExpressionPattern>(Pattern))
    Worklist.push_back(Expression->getExpr());
  else if (auto *Range = dyn_cast<RangePattern>(Pattern)) {
    Worklist.push_back(Range->getLower());
    Worklist.push_back(Range->getUpper());
  }
  while (!Worklist.empty()) {
    Stmt *Node = Worklist.pop_back_val();
    if (auto *Reference = dyn_cast<DeclRefExpr>(Node)) {
      if (Bindings.contains(Reference->getDecl())) {
        S.Diag(Reference->getExprLoc(),
               diag::err_pattern_binding_used_in_pattern)
            << Reference->getDecl();
        Invalid = true;
      }
    }
    for (Stmt *Child : Node->children())
      if (Child)
        Worklist.push_back(Child);
  }

  if (auto *Alternative = dyn_cast<AlternativePattern>(Pattern))
    if (MatchPattern *Selector = Alternative->getSelector())
      Invalid |= checkPatternBindingReferences(S, Selector, Bindings);

  for (MatchPattern *Child : Pattern->children())
    Invalid |= checkPatternBindingReferences(S, Child, Bindings);
  return Invalid;
}

static bool checkPatternBindingReferences(Sema &S, MatchPattern *Pattern) {
  llvm::SmallPtrSet<const ValueDecl *, 8> Bindings;
  collectPatternBindings(Pattern, Bindings);
  return checkPatternBindingReferences(S, Pattern, Bindings);
}

bool Sema::CheckMatchSubjectBindingReferences(Expr *Subject,
                                              MatchPattern *Pattern) {
  llvm::SmallPtrSet<const ValueDecl *, 8> Bindings;
  collectPatternBindings(Pattern, Bindings);

  SmallVector<Stmt *, 16> Worklist{Subject};
  while (!Worklist.empty()) {
    Stmt *Node = Worklist.pop_back_val();
    if (auto *Reference = dyn_cast<DeclRefExpr>(Node);
        Reference && Bindings.contains(Reference->getDecl())) {
      Diag(Reference->getExprLoc(), diag::err_pattern_binding_used_in_subject)
          << Reference->getDecl();
      return true;
    }
    for (Stmt *Child : Node->children())
      if (Child)
        Worklist.push_back(Child);
  }
  return false;
}

static VarDecl *BuildVarDecl(Sema &SemaRef, SourceLocation Loc, QualType Type,
                             Expr *Init, bool IsConstexpr = false,
                             bool IsFullExpression = true) {
  DeclContext *DC = SemaRef.CurContext;
  TypeSourceInfo *TInfo = SemaRef.Context.getTrivialTypeSourceInfo(Type, Loc);
  VarDecl *Decl = VarDecl::Create(SemaRef.Context, DC, Loc, Loc, /*Id=*/nullptr,
                                  Type, TInfo, SC_None);
  Decl->setImplicit();
  Decl->setConstexpr(IsConstexpr);
  // TODO: Consider ActOnInitializerError
  SemaRef.AddInitializerToDecl(Decl, Init, /*DirectInit=*/false,
                               IsFullExpression);
  SemaRef.FinalizeDeclaration(Decl);
  return Decl;
}

static bool hasFailedVariableInitialization(const VarDecl *Declaration) {
  return Declaration->isInvalidDecl() || !Declaration->hasInit() ||
         Declaration->getInit()->containsErrors();
}

static bool lookupStdTypeTraitMember(Sema &S, LookupResult &TraitMemberLookup,
                                     SourceLocation Loc, StringRef Trait,
                                     TemplateArgumentListInfo &Args,
                                     unsigned DiagID,
                                     QualType *TraitType = nullptr) {
  QualType TraitTy = getStdTypeTrait(S, Loc, Trait, Args, DiagID);
  if (TraitTy.isNull())
    return true;
  if (TraitType)
    *TraitType = TraitTy;

  CXXRecordDecl *RD = TraitTy->getAsCXXRecordDecl();
  assert(RD && "specialization of class template is not a class?");

  // Look up the member of the trait type.
  S.LookupQualifiedName(TraitMemberLookup, RD);
  return TraitMemberLookup.isAmbiguous();
}

// Copied from SemaDeclCXX.cpp
static TemplateArgumentLoc
getTrivialTypeTemplateArgument(Sema &S, SourceLocation Loc, QualType T) {
  return S.getTrivialTemplateArgumentLoc(TemplateArgument(T), QualType(), Loc);
}

static std::optional<bool>
satisfiesTypeConstraint(Sema &S, const ConceptReference *Constraint,
                        QualType Type) {
  TemplateArgumentListInfo Args;
  Args.addArgument(
      getTrivialTypeTemplateArgument(S, Constraint->getLocation(), Type));
  if (const ASTTemplateArgumentListInfo *Written =
          Constraint->getTemplateArgsAsWritten()) {
    Args.setLAngleLoc(Written->getLAngleLoc());
    Args.setRAngleLoc(Written->getRAngleLoc());
    for (const TemplateArgumentLoc &Arg : Written->arguments())
      Args.addArgument(Arg);
  }

  CXXScopeSpec SS;
  SS.Adopt(Constraint->getNestedNameSpecifierLoc());
  ExprResult Result = S.CheckConceptTemplateId(
      SS, Constraint->getTemplateKWLoc(), Constraint->getConceptNameInfo(),
      Constraint->getFoundDecl(),
      Constraint->getNamedConcept().getAsTemplateDecl(), &Args);
  if (Result.isInvalid())
    return std::nullopt;
  auto *Specialization = cast<ConceptSpecializationExpr>(Result.get());
  if (Specialization->isValueDependent())
    return std::nullopt;
  return Specialization->isSatisfied();
}

namespace {
struct AlternativeTraitsInfo {
  QualType Type;
  QualType IndexType;
  CXXRecordDecl *Record = nullptr;
  const MatchAlternativeDomain *Domain = nullptr;
  const MatchAlternativeProjectionInfo *Projections = nullptr;
  bool HasParameterizedIndexName = false;
  bool IsBuiltinPointer = false;
  bool IsOpen = false;
  bool OpenHasValue = false;
};

} // namespace

static ExprResult buildAlternativeValueFromReflection(Sema &S,
                                                      SourceLocation Loc,
                                                      const APValue &Value) {
  auto *Reflection =
      CXXReflectExpr::Create(S.Context, Loc, SourceRange(Loc, Loc), Value);
  SpliceResult Splice = S.BuildSpliceSpecifier(Loc, Reflection, Loc, nullptr);
  if (Splice.isInvalid())
    return ExprError();
  ExprResult Result = S.BuildReflectionSpliceExpr(
      SourceLocation(), Splice.get(), /*AllowMemberReference=*/false);
  if (Result.isInvalid())
    return ExprError();
  return cast<CXXSpliceExpr>(Result.get())->getModel();
}

static const APValue &getAlternativeDescriptor(const APValue &Array,
                                               unsigned Index) {
  if (Index < Array.getArrayInitializedElts())
    return Array.getArrayInitializedElt(Index);
  return Array.getArrayFiller();
}

static bool
readAlternativeDescriptors(Sema &S, SourceLocation Loc, QualType SubjectType,
                           Expr *AlternativesExpr,
                           SmallVectorImpl<MatchAlternativeState> &States) {
  QualType AlternativesType = S.getCompletedType(AlternativesExpr);
  const auto *ArrayType = S.Context.getAsConstantArrayType(AlternativesType);
  if (!ArrayType || ArrayType->getSize().getActiveBits() > 32) {
    S.Diag(Loc, diag::err_alternative_traits_alternatives_invalid)
        << SubjectType;
    return true;
  }

  const auto *Descriptor = ArrayType->getElementType()->getAsCXXRecordDecl();
  if (!Descriptor || !Descriptor->isInStdNamespace() ||
      Descriptor->getName() != "alternative_info") {
    S.Diag(Loc, diag::err_alternative_traits_alternatives_invalid)
        << SubjectType;
    return true;
  }

  unsigned InfoField = UINT_MAX;
  unsigned EmptyField = UINT_MAX;
  unsigned FieldIndex = 0;
  for (FieldDecl *Field : Descriptor->fields()) {
    if (Field->getName() == "info")
      InfoField = FieldIndex;
    else if (Field->getName() == "empty")
      EmptyField = FieldIndex;
    ++FieldIndex;
  }
  if (InfoField == UINT_MAX || EmptyField == UINT_MAX) {
    S.Diag(Loc, diag::err_alternative_traits_alternatives_invalid)
        << SubjectType;
    return true;
  }

  auto *AlternativesDecl =
      dyn_cast<VarDecl>(cast<DeclRefExpr>(AlternativesExpr)->getDecl());
  const APValue *Array =
      AlternativesDecl ? AlternativesDecl->evaluateValue() : nullptr;
  if (!Array || !Array->isArray()) {
    S.Diag(Loc, diag::err_alternative_traits_alternatives_invalid)
        << SubjectType;
    return true;
  }

  unsigned Size = ArrayType->getSize().getLimitedValue(UINT_MAX);
  States.reserve(Size);
  for (unsigned I = 0; I < Size; ++I) {
    const APValue &Element = getAlternativeDescriptor(*Array, I);
    if (!Element.isStruct() ||
        Element.getStructNumFields() <= std::max(InfoField, EmptyField)) {
      S.Diag(Loc, diag::err_alternative_traits_alternatives_invalid)
          << SubjectType;
      return true;
    }

    const APValue &ReflectedInfo = Element.getStructField(InfoField);
    bool HasType = ReflectedInfo.isReflectedType();
    QualType Type = HasType ? ReflectedInfo.getReflectedType() : QualType();

    Expr *ValueExpr = nullptr;
    const ValueDecl *ValueDeclaration = nullptr;
    if (!ReflectedInfo.isNullReflection() && !HasType) {
      APValue Constant;
      SmallVector<PartialDiagnosticAt, 4> Diags;
      auto Evaluate = [&](APValue &Result, const Expr *E, bool) {
        Expr::EvalResult Evaluation;
        Evaluation.Diag = &Diags;
        if (!E->EvaluateAsRValue(Evaluation, S.Context,
                                 /*InConstantContext=*/true))
          return false;
        Result = std::move(Evaluation.Val);
        return true;
      };
      auto Diagnose = [&](SourceLocation DiagLoc,
                          unsigned DiagID) -> PartialDiagnostic & {
        Diags.emplace_back(DiagLoc, S.PDiag(DiagID));
        return Diags.back().second;
      };
      ExprResult Result = ExprError();
      if (ReflectedInfo.isReflection() &&
          !Metafunction::EvaluateConstantOf(Constant, S.Context, ReflectedInfo,
                                            Evaluate, Diagnose,
                                            SourceRange(Loc, Loc)))
        Result = buildAlternativeValueFromReflection(S, Loc, Constant);
      if (Result.isInvalid()) {
        S.Diag(Loc, diag::err_alternative_info_invalid)
            << SubjectType << I << "reflection";
        for (const PartialDiagnosticAt &Diag : Diags)
          S.Diag(Diag.first, Diag.second);
        return true;
      }
      ValueExpr = Result.get();

      if (ReflectedInfo.isReflectedDecl())
        ValueDeclaration = ReflectedInfo.getReflectedDecl();
    }

    const APValue &Empty = Element.getStructField(EmptyField);
    if (!Empty.isInt()) {
      S.Diag(Loc, diag::err_alternative_info_invalid)
          << SubjectType << I << "empty flag";
      return true;
    }
    bool IsEmpty = Empty.getInt().getBoolValue();
    States.push_back({Type, ValueExpr, IsEmpty, ValueDeclaration});
  }
  return false;
}

static bool initializeAlternativeTraitsInfo(
    Sema &S, SourceLocation Loc, QualType SubjectType, QualType TraitType,
    LookupResult &AlternativesLookup, bool AllowOpen,
    AlternativeTraitsInfo &Info, Sema::MatchProjectionCache *Cache) {
  Info.Type = TraitType;
  Info.Record = TraitType->getAsCXXRecordDecl();
  if (!Info.Record)
    return true;

  if (AlternativesLookup.empty()) {
    LookupResult TryCastLookup(S, S.PP.getIdentifierInfo("try_cast"), Loc,
                               Sema::LookupOrdinaryName);
    S.LookupQualifiedName(TryCastLookup, Info.Record);
    if (!AllowOpen || TryCastLookup.empty()) {
      S.Diag(Loc, diag::err_alternative_traits_member_missing)
          << SubjectType
          << (AllowOpen ? "either 'alternatives' or 'try_cast'"
                        : "'alternatives'");
      return true;
    }
    Info.IsOpen = true;
    LookupResult HasValueLookup(S, S.PP.getIdentifierInfo("has_value"), Loc,
                                Sema::LookupOrdinaryName);
    S.LookupQualifiedName(HasValueLookup, Info.Record);
    Info.OpenHasValue = !HasValueLookup.empty();
    return false;
  }

  if (Cache)
    for (const MatchAlternativeDomain *Domain : Cache->AlternativeDomains)
      if (S.Context.hasSameType(Domain->TraitsType, TraitType)) {
        Info.Domain = Domain;
        return false;
      }

  EnterExpressionEvaluationContext ConstantEvaluated(
      S, Sema::ExpressionEvaluationContext::ConstantEvaluated);
  ExprResult AlternativesExpr =
      S.BuildDeclarationNameExpr(CXXScopeSpec(), AlternativesLookup, false);
  if (AlternativesExpr.isInvalid() ||
      !isa<DeclRefExpr>(AlternativesExpr.get()->IgnoreParenImpCasts()))
    return true;
  AlternativesExpr = AlternativesExpr.get()->IgnoreParenImpCasts();
  SmallVector<MatchAlternativeState, 4> States;
  if (readAlternativeDescriptors(S, Loc, SubjectType, AlternativesExpr.get(),
                                 States))
    return true;

  LookupResult ResidualLookup(S, S.PP.getIdentifierInfo("has_residual_states"),
                              Loc, Sema::LookupOrdinaryName);
  S.LookupQualifiedName(ResidualLookup, Info.Record);
  if (ResidualLookup.empty()) {
    S.Diag(Loc, diag::err_alternative_traits_member_missing)
        << SubjectType << "'has_residual_states'";
    return true;
  }
  ExprResult ResidualExpr =
      S.BuildDeclarationNameExpr(CXXScopeSpec(), ResidualLookup, false);
  if (ResidualExpr.isInvalid())
    return true;
  llvm::APSInt ResidualValue(1);
  if (S.VerifyIntegerConstantExpression(ResidualExpr.get(), &ResidualValue)
          .isInvalid())
    return true;
  Info.Domain = new (S.Context) MatchAlternativeDomain{
      TraitType, ArrayRef(States).copy(S.Context), ResidualValue.isZero()};
  if (Cache)
    Cache->AlternativeDomains.push_back(Info.Domain);
  return false;
}

static bool lookupAlternativeTraits(Sema &S, SourceLocation Loc,
                                    QualType SubjectType,
                                    AlternativeTraitsInfo &Info,
                                    Sema::MatchProjectionCache *Cache) {
  SubjectType = SubjectType.getNonReferenceType().getUnqualifiedType();
  if (const auto *Pointer = SubjectType->getAs<PointerType>()) {
    Info.Type = SubjectType;
    Info.IndexType = S.Context.BoolTy;
    Info.IsBuiltinPointer = true;
    if (Cache)
      for (const auto &Cached : Cache->AlternativeProjections)
        if (S.Context.hasSameType(Cached.Signature->Domain->TraitsType,
                                  SubjectType)) {
          Info.Domain = Cached.Signature->Domain;
          Info.Projections = Cached.Signature;
          return false;
        }
    const MatchAlternativeState States[] = {
        {QualType(), nullptr, true},
        {Pointer->getPointeeType(), nullptr, false}};
    Info.Domain = new (S.Context)
        MatchAlternativeDomain{SubjectType, ArrayRef(States).copy(S.Context)};
    const QualType Types[] = {S.Context.VoidTy, Pointer->getPointeeType()};
    const ExprValueKind ValueKinds[] = {VK_PRValue, VK_LValue};
    Info.Projections = new (S.Context) MatchAlternativeProjectionInfo{
        Info.Domain, Info.IndexType, ArrayRef(Types).copy(S.Context),
        ArrayRef(ValueKinds).copy(S.Context)};
    if (Cache) {
      Cache->AlternativeDomains.push_back(Info.Domain);
      Cache->AlternativeProjections.push_back(
          {Info.Projections, SubjectType, VK_PRValue, OK_Ordinary});
    }
    return false;
  }

  TemplateArgumentListInfo TraitArgs(Loc, Loc);
  TraitArgs.addArgument(getTrivialTypeTemplateArgument(S, Loc, SubjectType));

  LookupResult AlternativesLookup(S, S.PP.getIdentifierInfo("alternatives"),
                                  Loc, Sema::LookupOrdinaryName);
  if (lookupStdTypeTraitMember(S, AlternativesLookup, Loc, "alternative_traits",
                               TraitArgs, diag::err_alternative_traits_missing,
                               &Info.Type))
    return true;
  return initializeAlternativeTraitsInfo(S, Loc, SubjectType, Info.Type,
                                         AlternativesLookup,
                                         /*AllowOpen=*/true, Info, Cache);
}

static Expr *buildAlternativeDiscriminatorObject(Sema &S, SourceLocation Loc,
                                                 QualType Type) {
  // Name selection is member access on the discriminator saved at runtime.
  // Use an uninitialized stand-in here so looking up a static name does not
  // evaluate index(subject) while the pattern is being checked.
  TypeSourceInfo *TInfo = S.Context.getTrivialTypeSourceInfo(Type, Loc);
  VarDecl *Decl = VarDecl::Create(S.Context, S.CurContext, Loc, Loc,
                                  /*Id=*/nullptr, Type, TInfo, SC_None);
  Decl->setImplicit();
  return S.BuildDeclRefExpr(Decl, Type, VK_LValue, Loc);
}

static std::optional<unsigned>
lookupAlternativeName(Sema &S, SourceLocation Loc, QualType SubjectType,
                      const AlternativeTraitsInfo &Info, IdentifierInfo *Name) {
  if (Info.IsBuiltinPointer) {
    unsigned Index;
    if (Name->isStr("null"))
      Index = 0;
    else if (Name->isStr("value"))
      Index = 1;
    else {
      S.Diag(Loc, diag::err_alternative_name_not_found) << Name << SubjectType;
      return std::nullopt;
    }
    return Index;
  }

  const auto *IndexEnumType = Info.IndexType->getAs<EnumType>();
  EnumDecl *DiscriminatorEnum =
      IndexEnumType ? IndexEnumType->getDecl() : nullptr;
  LookupResult NameLookup(S, Name, Loc, Sema::LookupOrdinaryName);
  llvm::APSInt Value(32);
  if (DiscriminatorEnum) {
    // An enum with a fixed underlying type is a complete type before its
    // enumerators have been instantiated. Require the enum declaration itself,
    // not merely its type, to be complete.
    if (S.RequireCompleteEnumDecl(DiscriminatorEnum, Loc, /*SS=*/nullptr))
      return std::nullopt;

    S.LookupQualifiedName(NameLookup, DiscriminatorEnum);
    EnumConstantDecl *NameDecl = nullptr;
    for (NamedDecl *Decl : NameLookup)
      if (auto *Enumerator =
              dyn_cast<EnumConstantDecl>(Decl->getUnderlyingDecl())) {
        NameDecl = Enumerator;
        break;
      }
    if (!NameDecl) {
      S.Diag(Loc, diag::err_alternative_name_not_found) << Name << SubjectType;
      return std::nullopt;
    }
    Value = NameDecl->getInitVal();
  } else if (auto *DiscriminatorRecord = const_cast<CXXRecordDecl *>(
                 Info.IndexType->getAsCXXRecordDecl())) {
    if (S.RequireCompleteType(Loc, Info.IndexType, diag::err_incomplete_type))
      return std::nullopt;
    S.LookupQualifiedName(NameLookup, DiscriminatorRecord);
    if (NameLookup.empty()) {
      S.Diag(Loc, diag::err_alternative_name_not_found) << Name << SubjectType;
      return std::nullopt;
    }
    Expr *Discriminator =
        buildAlternativeDiscriminatorObject(S, Loc, Info.IndexType);
    CXXScopeSpec SS;
    ExprResult NameExpr = S.BuildMemberReferenceExpr(
        Discriminator, Info.IndexType, Loc, /*IsArrow=*/false, SS,
        SourceLocation(), /*FirstQualifierInScope=*/nullptr,
        DeclarationNameInfo(Name, Loc), /*TemplateArgs=*/nullptr,
        S.getCurScope());
    if (NameExpr.isInvalid() ||
        S.VerifyIntegerConstantExpression(NameExpr.get(), &Value).isInvalid())
      return std::nullopt;
  } else {
    S.Diag(Loc, diag::err_alternative_name_not_found) << Name << SubjectType;
    return std::nullopt;
  }

  if (Value.isSigned() && Value.isNegative()) {
    S.Diag(Loc, diag::err_alternative_name_not_found) << Name << SubjectType;
    return std::nullopt;
  }
  uint64_t Index = Value.getLimitedValue(UINT_MAX);
  if (Index >= Info.Domain->States.size()) {
    S.Diag(Loc, diag::err_alternative_name_not_found) << Name << SubjectType;
    return std::nullopt;
  }
  return static_cast<unsigned>(Index);
}

static std::optional<unsigned>
lookupParameterizedAlternativeName(Sema &S, QualType SubjectType,
                                   const AlternativeTraitsInfo &Info,
                                   AlternativePattern *Pattern) {
  SourceLocation Loc = Pattern->getDiscriminatorRange().getBegin();
  auto *DiscriminatorRecord =
      const_cast<CXXRecordDecl *>(Info.IndexType->getAsCXXRecordDecl());
  if (Info.IsBuiltinPointer || !DiscriminatorRecord) {
    S.Diag(Loc, diag::err_alternative_name_not_found)
        << Pattern->getName() << SubjectType;
    return std::nullopt;
  }
  if (S.RequireCompleteType(Loc, Info.IndexType, diag::err_incomplete_type))
    return std::nullopt;

  Expr *Argument = Pattern->getParameterizedNameArgument()->getExpr();
  if (Pattern->getName()->isStr("index")) {
    llvm::APSInt ArgumentValue(32);
    if (S.VerifyIntegerConstantExpression(Argument, &ArgumentValue).isInvalid())
      return std::nullopt;
    if (ArgumentValue.isNegative() ||
        ArgumentValue.uge(Info.Domain->States.size())) {
      S.Diag(Argument->getExprLoc(), diag::err_alternative_index_out_of_range)
          << toString(ArgumentValue, 10) << Info.Domain->States.size();
      return std::nullopt;
    }
  }

  LookupResult NameLookup(S, Pattern->getName(), Loc, Sema::LookupOrdinaryName);
  S.LookupQualifiedName(NameLookup, DiscriminatorRecord);
  bool HasVariableTemplate = llvm::any_of(NameLookup, [](NamedDecl *Decl) {
    return isa<VarTemplateDecl>(Decl->getUnderlyingDecl());
  });
  if (!HasVariableTemplate) {
    S.Diag(Loc, diag::err_alternative_name_not_found)
        << Pattern->getName() << SubjectType;
    return std::nullopt;
  }

  TemplateArgumentListInfo Args(Argument->getBeginLoc(), Argument->getEndLoc());
  Args.addArgument(TemplateArgumentLoc(
      TemplateArgument(Argument, /*IsCanonical=*/false), Argument));
  Expr *Discriminator =
      buildAlternativeDiscriminatorObject(S, Loc, Info.IndexType);
  CXXScopeSpec SS;
  ExprResult Name = S.BuildMemberReferenceExpr(
      Discriminator, Info.IndexType, Loc, /*IsArrow=*/false, SS,
      SourceLocation(), /*FirstQualifierInScope=*/nullptr,
      DeclarationNameInfo(Pattern->getName(), Loc), &Args, S.getCurScope());
  if (Name.isInvalid())
    return std::nullopt;

  llvm::APSInt IndexValue(32);
  if (S.VerifyIntegerConstantExpression(Name.get(), &IndexValue).isInvalid())
    return std::nullopt;
  if (IndexValue.isNegative() || IndexValue.uge(Info.Domain->States.size())) {
    S.Diag(Argument->getExprLoc(), diag::err_alternative_index_out_of_range)
        << toString(IndexValue, 10) << Info.Domain->States.size();
    return std::nullopt;
  }
  return static_cast<unsigned>(IndexValue.getZExtValue());
}

static ExprResult buildAlternativeTraitsCall(Sema &S, SourceLocation Loc,
                                             const AlternativeTraitsInfo &Info,
                                             StringRef Member, Expr *Subject) {
  if (Info.IsBuiltinPointer) {
    if (Member == "index")
      return S.PerformContextuallyConvertToBool(Subject);
    llvm_unreachable("unexpected built-in pointer alternative operation");
  }

  LookupResult MemberLookup(S, S.PP.getIdentifierInfo(Member), Loc,
                            Sema::LookupOrdinaryName);
  S.LookupQualifiedName(MemberLookup, Info.Record);
  if (MemberLookup.empty())
    return ExprError();

  CXXScopeSpec SS;
  SS.MakeTrivial(S.Context, NestedNameSpecifier(Info.Type.getTypePtr()), Loc);
  ExprResult Callee = S.BuildDeclarationNameExpr(SS, MemberLookup, false);
  if (Callee.isInvalid())
    return ExprError();
  return S.BuildCallExpr(nullptr, Callee.get(), Loc, Subject, Loc);
}

static ExprResult buildAlternativeStateValue(Sema &S, SourceLocation Loc,
                                             QualType StateType,
                                             unsigned Index) {
  ExprResult Value = S.ActOnIntegerConstant(Loc, Index);
  if (Value.isInvalid())
    return ExprError();
  return S.BuildCXXNamedCast(Loc, tok::kw_static_cast,
                             S.Context.getTrivialTypeSourceInfo(StateType, Loc),
                             Value.get(), SourceRange(Loc), SourceRange(Loc));
}

static ExprResult
buildAlternativeTraitsGetCall(Sema &S, SourceLocation Loc,
                              const AlternativeTraitsInfo &Info, Expr *Subject,
                              unsigned Index) {
  if (Info.IsBuiltinPointer) {
    assert(Index == 1 && "unexpected built-in pointer projection");
    if (Subject->getType()->getPointeeType()->isVoidType())
      return S.ImpCastExprToType(Subject, S.Context.VoidTy, CK_ToVoid);
    return S.CreateBuiltinUnaryOp(Loc, UO_Deref, Subject);
  }

  LookupResult GetLookup(S, S.PP.getIdentifierInfo("get"), Loc,
                         Sema::LookupOrdinaryName);
  S.LookupQualifiedName(GetLookup, Info.Record);
  if (GetLookup.empty())
    return ExprError();

  ExprResult State = buildAlternativeStateValue(S, Loc, Info.IndexType, Index);
  if (State.isInvalid())
    return ExprError();
  TemplateArgumentListInfo Args(Loc, Loc);
  Args.addArgument(TemplateArgumentLoc(
      TemplateArgument(State.get(), /*IsCanonical=*/false), State.get()));

  CXXScopeSpec SS;
  SS.MakeTrivial(S.Context, NestedNameSpecifier(Info.Type.getTypePtr()), Loc);
  ExprResult Callee = S.BuildTemplateIdExpr(
      SS, SourceLocation(), GetLookup, /*RequiresADL=*/false, &Args);
  if (Callee.isInvalid())
    return ExprError();
  return S.BuildCallExpr(nullptr, Callee.get(), Loc, Subject, Loc);
}

static QualType getAlternativeProjectionBindingType(Sema &S, SourceLocation Loc,
                                                    QualType AdvertisedType,
                                                    Expr *Projection) {
  if (AdvertisedType->isVoidType())
    return AdvertisedType;

  // alternative_traits is selected using the unqualified subject type, so
  // carry the cv-qualification supplied by get<I> onto its advertised type.
  // As with a tuple-like structured binding, the initializer's value category
  // then determines whether the synthesized binding is a value, T&, or T&&.
  if (!AdvertisedType->isReferenceType())
    AdvertisedType = AdvertisedType.withCVRQualifiers(
        AdvertisedType.getCVRQualifiers() |
        Projection->getType().getCVRQualifiers());
  if (Projection->isPRValue())
    return AdvertisedType;
  return S.BuildReferenceType(AdvertisedType, Projection->isLValue(), Loc,
                              DeclarationName());
}

static bool determineAlternativeProjections(Sema &S, SourceLocation Loc,
                                            Expr *Subject,
                                            AlternativeTraitsInfo &Info,
                                            Sema::MatchProjectionCache *Cache) {
  if (Info.IsBuiltinPointer)
    return false;

  if (Cache) {
    auto Cached = llvm::find_if(
        Cache->AlternativeProjections,
        [&](const Sema::MatchProjectionCache::AlternativeProjectionInfo &P) {
          return P.Signature->Domain == Info.Domain &&
                 S.Context.hasSameType(P.SubjectType, Subject->getType()) &&
                 P.SubjectValueKind == Subject->getValueKind() &&
                 P.SubjectObjectKind == Subject->getObjectKind();
        });
    if (Cached != Cache->AlternativeProjections.end()) {
      Info.Projections = Cached->Signature;
      Info.IndexType = Info.Projections->IndexType;
      Info.HasParameterizedIndexName =
          Info.Projections->HasParameterizedIndexName;
      return false;
    }
  }

  auto *Probe = new (S.Context)
      OpaqueValueExpr(Loc, Subject->getType(), Subject->getValueKind(),
                      Subject->getObjectKind(), Subject);
  {
    EnterExpressionEvaluationContext Unevaluated(
        S, Sema::ExpressionEvaluationContext::Unevaluated);
    Sema::SFINAETrap Trap(S, /*ForValidityCheck=*/true);
    ExprResult IndexCall =
        buildAlternativeTraitsCall(S, Loc, Info, "index", Probe);
    if (!IndexCall.isUsable() || Trap.hasErrorOccurred())
      return true;
    Info.IndexType =
        IndexCall.get()->getType().getNonReferenceType().getUnqualifiedType();
    if (!Info.IndexType->isStructuralType()) {
      S.Diag(Loc, diag::err_alternative_traits_member_missing)
          << Subject->getType().getNonReferenceType().getUnqualifiedType()
          << "structural-valued 'index'";
      return true;
    }
    if (auto *Record =
            const_cast<CXXRecordDecl *>(Info.IndexType->getAsCXXRecordDecl())) {
      LookupResult IndexName(S, S.PP.getIdentifierInfo("index"), Loc,
                             Sema::LookupOrdinaryName);
      S.LookupQualifiedName(IndexName, Record);
      Info.HasParameterizedIndexName =
          llvm::any_of(IndexName, [](NamedDecl *Decl) {
            return isa<VarTemplateDecl>(Decl->getUnderlyingDecl());
          });
    }
  }

  SmallVector<QualType, 4> ProjectionTypes;
  SmallVector<ExprValueKind, 4> ProjectionValueKinds;
  ProjectionTypes.reserve(Info.Domain->States.size());
  ProjectionValueKinds.reserve(Info.Domain->States.size());
  for (unsigned I = 0; I < Info.Domain->States.size(); ++I) {
    if (Info.Domain->States[I].IsEmpty &&
        Info.Domain->States[I].isProjectable()) {
      S.Diag(Loc, diag::err_alternative_info_empty_and_typed)
          << Subject->getType().getNonReferenceType().getUnqualifiedType() << I;
      return true;
    }

    if (!Info.Domain->States[I].isProjectable()) {
      ProjectionTypes.push_back(S.Context.VoidTy);
      ProjectionValueKinds.push_back(VK_PRValue);
      continue;
    }

    bool IsCompatible = false;
    QualType ProjectionType = S.Context.VoidTy;
    ExprValueKind ProjectionValueKind = VK_PRValue;
    {
      EnterExpressionEvaluationContext Unevaluated(
          S, Sema::ExpressionEvaluationContext::Unevaluated);
      Sema::SFINAETrap Trap(S, /*ForValidityCheck=*/true);
      ExprResult GetCall =
          buildAlternativeTraitsGetCall(S, Loc, Info, Probe, I);
      if (GetCall.isUsable() && !Trap.hasErrorOccurred()) {
        ProjectionType = GetCall.get()->getType();
        ProjectionValueKind = GetCall.get()->getValueKind();
        QualType AdvertisedType = Info.Domain->States[I].Type;
        if (AdvertisedType->isVoidType()) {
          IsCompatible = ProjectionType->isVoidType();
        } else if (!ProjectionType->isVoidType()) {
          QualType BindingType = getAlternativeProjectionBindingType(
              S, Loc, AdvertisedType, GetCall.get());
          VarDecl *Binding = BuildVarDecl(S, Loc, BindingType, GetCall.get());
          IsCompatible = !hasFailedVariableInitialization(Binding) &&
                         !Trap.hasErrorOccurred();
        }
      }
    }

    if (!IsCompatible) {
      S.Diag(Loc, diag::err_alternative_type_without_projection)
          << Subject->getType().getNonReferenceType().getUnqualifiedType() << I
          << Info.Domain->States[I].Type;
      return true;
    }

    ProjectionTypes.push_back(ProjectionType);
    ProjectionValueKinds.push_back(ProjectionValueKind);
  }

  Info.Projections = new (S.Context) MatchAlternativeProjectionInfo{
      Info.Domain, Info.IndexType, ArrayRef(ProjectionTypes).copy(S.Context),
      ArrayRef(ProjectionValueKinds).copy(S.Context),
      Info.HasParameterizedIndexName};
  if (Cache)
    Cache->AlternativeProjections.push_back(
        {Info.Projections, Subject->getType(), Subject->getValueKind(),
         Subject->getObjectKind()});
  return false;
}

static void storeAlternativeTraitsInfo(Sema &S, MatchPatternInfo &PatternInfo,
                                       const AlternativeTraitsInfo &Traits,
                                       ArrayRef<unsigned> Selected,
                                       bool IsAlternativeValuePattern = false) {
  PatternInfo.Alternatives = Traits.Projections;
  PatternInfo.SelectedAlternatives = Selected.copy(S.Context);
  if (IsAlternativeValuePattern)
    PatternInfo.TestKind = MatchPatternTestKind::AlternativeDiscriminator;
}

static bool tryLookupAlternativeTraitsForValuePattern(
    Sema &S, SourceLocation Loc, QualType SubjectType,
    AlternativeTraitsInfo &Info, Sema::MatchProjectionCache *Cache) {
  SubjectType = SubjectType.getNonReferenceType().getUnqualifiedType();
  if (!SubjectType->isRecordType())
    return false;

  TemplateArgumentListInfo TraitArgs(Loc, Loc);
  TraitArgs.addArgument(getTrivialTypeTemplateArgument(S, Loc, SubjectType));

  LookupResult AlternativesLookup(S, S.PP.getIdentifierInfo("alternatives"),
                                  Loc, Sema::LookupOrdinaryName);
  Sema::SFINAETrap Trap(S, /*ForValidityCheck=*/true);
  if (lookupStdTypeTraitMember(S, AlternativesLookup, Loc, "alternative_traits",
                               TraitArgs, /*DiagID=*/0, &Info.Type) ||
      AlternativesLookup.empty())
    return false;
  return !Trap.hasErrorOccurred() &&
         !initializeAlternativeTraitsInfo(S, Loc, SubjectType, Info.Type,
                                          AlternativesLookup,
                                          /*AllowOpen=*/false, Info, Cache);
}

static bool alternativeValueMatchesPattern(Sema &S, Expr *Pattern,
                                           Expr *Value) {
  QualType PatternType =
      Pattern->getType().getNonReferenceType().getUnqualifiedType();
  QualType ValueType =
      Value->getType().getNonReferenceType().getUnqualifiedType();
  if (!S.Context.hasSameType(PatternType, ValueType))
    return false;

  Expr::EvalResult PatternResult;
  Expr::EvalResult ValueResult;
  if (!Pattern->EvaluateAsRValue(PatternResult, S.Context,
                                 /*InConstantContext=*/true) ||
      !Value->EvaluateAsRValue(ValueResult, S.Context,
                               /*InConstantContext=*/true))
    return false;

  llvm::FoldingSetNodeID PatternID;
  llvm::FoldingSetNodeID AdvertisedID;
  PatternResult.Val.Profile(PatternID);
  ValueResult.Val.Profile(AdvertisedID);
  return PatternID == AdvertisedID;
}

const MatchAlternativeDomain *
Sema::LookupMatchAlternativeDomainForDiagnostic(SourceLocation Loc,
                                                QualType SubjectType) {
  AlternativeTraitsInfo Traits;
  if (!tryLookupAlternativeTraitsForValuePattern(*this, Loc, SubjectType,
                                                 Traits,
                                                 /*Cache=*/nullptr))
    return nullptr;
  return Traits.Domain;
}

static bool buildAlternativeValuePatternCondition(
    Sema &S, SourceLocation Loc, Expr *Subject,
    const AlternativeTraitsInfo &Traits, MatchPatternInfo &PatternInfo,
    Sema::MatchPatternCheckingContext *CheckingContext);

static bool classifyAlternativeValuePattern(
    Sema &S, Expr *Subject, ExpressionPattern *Pattern,
    MatchPatternInfo &PatternInfo,
    Sema::MatchPatternCheckingContext *CheckingContext) {
  if (Subject->isTypeDependent() || Pattern->getExpr()->isValueDependent())
    return false;

  AlternativeTraitsInfo Traits;
  SmallVector<unsigned, 1> Selected;
  Sema::MatchProjectionCache *Cache =
      CheckingContext ? &CheckingContext->Projections : nullptr;
  QualType SubjectType =
      Subject->getType().getNonReferenceType().getUnqualifiedType();
  if (SubjectType->isPointerType()) {
    if (Pattern->getExpr()->isNullPointerConstant(
            S.Context, Expr::NPC_ValueDependentIsNotNull) == Expr::NPCK_NotNull)
      return false;
    if (lookupAlternativeTraits(S, Pattern->getBeginLoc(), SubjectType, Traits,
                                Cache))
      return true;
    Selected.push_back(0);
  } else {
    if (!tryLookupAlternativeTraitsForValuePattern(S, Pattern->getBeginLoc(),
                                                   SubjectType, Traits, Cache))
      return false;
    if (determineAlternativeProjections(S, Pattern->getBeginLoc(), Subject,
                                        Traits, Cache))
      return true;
    for (unsigned I = 0; I < Traits.Domain->States.size(); ++I)
      if (Traits.Domain->States[I].Value &&
          alternativeValueMatchesPattern(S, Pattern->getExpr(),
                                         Traits.Domain->States[I].Value))
        Selected.push_back(I);
    if (Selected.empty())
      return false;
  }

  storeAlternativeTraitsInfo(S, PatternInfo, Traits, Selected,
                             /*IsAlternativeValuePattern=*/true);
  return buildAlternativeValuePatternCondition(
      S, Pattern->getBeginLoc(), Subject, Traits, PatternInfo, CheckingContext);
}

static ExprResult buildConstantPatternValue(Sema &S, Expr *Pattern,
                                            bool Diagnose) {
  if (Pattern->isTypeDependent() || Pattern->isValueDependent())
    return Pattern;

  // An overload set has no value until a use provides a target. Preserve it
  // for equality or invocation to resolve.
  if (Pattern->getType() == S.Context.OverloadTy)
    return Pattern;

  // A direct call to an immediate function does not form a function pointer.
  // Preserve the function designator so consteval predicates remain usable.
  if (const auto *DRE =
          dyn_cast<DeclRefExpr>(Pattern->IgnoreParenImpCasts()))
    if (const auto *FD = dyn_cast<FunctionDecl>(DRE->getDecl());
        FD && FD->isImmediateFunction())
      return Pattern;

  Expr::EvalResult DirectResult;
  if (Pattern->EvaluateAsConstantExpr(DirectResult, S.Context,
                                      Expr::ConstantExprKind::Normal))
    return ConstantExpr::Create(S.Context, Pattern, DirectResult.Val);

  ExprResult Converted = S.DefaultFunctionArrayLvalueConversion(Pattern);
  if (Converted.isInvalid())
    return ExprError();

  SmallVector<PartialDiagnosticAt, 8> Notes;
  Expr::EvalResult Result;
  Result.Diag = &Notes;
  if (!Converted.get()->EvaluateAsConstantExpr(
          Result, S.Context, Expr::ConstantExprKind::Normal)) {
    if (Diagnose) {
      S.Diag(Pattern->getBeginLoc(), diag::err_expr_not_cce)
          << CCEKind::PatternExpr << Pattern->getSourceRange();
      for (const PartialDiagnosticAt &Note : Notes)
        S.Diag(Note.first, Note.second);
    }
    return ExprError();
  }
  return Pattern;
}

static bool hasStructuralValuePatternOperands(Expr *Subject, Expr *Pattern) {
  QualType SubjectType = Subject->getType().getNonReferenceType();
  QualType PatternType = Pattern->getType().getNonReferenceType();
  return (SubjectType->isArithmeticType() || SubjectType->isEnumeralType()) &&
         (PatternType->isArithmeticType() || PatternType->isEnumeralType());
}

static ExprResult buildConstantRangeEndpoint(Sema &S, Expr *Endpoint) {
  ExprResult Result = buildConstantPatternValue(S, Endpoint, /*Diagnose=*/true);
  if (Result.isInvalid() || Endpoint->isTypeDependent())
    return Result;
  if (!Endpoint->getType()->isIntegralOrEnumerationType()) {
    S.Diag(Endpoint->getBeginLoc(), diag::err_range_pattern_not_integral)
        << /*Endpoint=*/0 << Endpoint->getType();
    return ExprError();
  }
  return Result;
}

static ExprResult buildStructuralValuePatternCondition(
    Sema &S, SourceLocation Loc, Expr *Subject, Expr *Pattern) {
  ExprResult ConvertedSubject = S.DefaultLvalueConversion(Subject);
  ExprResult ConvertedPattern = S.DefaultLvalueConversion(Pattern);
  if (ConvertedSubject.isInvalid() || ConvertedPattern.isInvalid())
    return ExprError();
  if (S.ConvertArithmeticOrEnumeralThreeWayCompareOperands(
          ConvertedSubject, ConvertedPattern, Loc)
          .isNull())
    return ExprError();
  return S.CreateBuiltinBinOp(Loc, BO_EQ, ConvertedSubject.get(),
                              ConvertedPattern.get());
}

static ExprResult buildExpressionPatternCondition(Sema &S, Scope *Scope,
                                                  SourceLocation Loc,
                                                  Expr *Subject, Expr *Pattern,
                                                  MatchPatternTestKind Kind) {
  ExprResult Condition;
  switch (Kind) {
  case MatchPatternTestKind::None:
  case MatchPatternTestKind::AlternativeDiscriminator:
    llvm_unreachable("not an expression comparison or predicate");
  case MatchPatternTestKind::StructuralEquality:
    Condition =
        buildStructuralValuePatternCondition(S, Loc, Subject, Pattern);
    break;
  case MatchPatternTestKind::Equality:
    Condition =
        S.ActOnBinOp(Scope, Loc, tok::TokenKind::equalequal, Pattern, Subject);
    break;
  case MatchPatternTestKind::Invocation: {
    Expr *Callee = new (S.Context) ParenExpr(Loc, Loc, Pattern);
    Condition = S.BuildCallExpr(Scope, Callee, Loc, Subject, Loc);
    break;
  }
  }
  if (Condition.isInvalid())
    return ExprError();
  return S.PerformContextuallyConvertToBool(Condition.get());
}

static ExprResult probeExpressionPatternCondition(Sema &S, Scope *Scope,
                                                  SourceLocation Loc,
                                                  Expr *Subject, Expr *Pattern,
                                                  MatchPatternTestKind Kind) {
  auto *SubjectProbe = new (S.Context)
      OpaqueValueExpr(Loc, Subject->getType(), Subject->getValueKind(),
                      Subject->getObjectKind(), Subject);
  Expr *PatternProbe = Pattern;
  if (Pattern->getType() != S.Context.OverloadTy)
    PatternProbe = new (S.Context)
        OpaqueValueExpr(Loc, Pattern->getType(), Pattern->getValueKind(),
                        Pattern->getObjectKind(), Pattern);
  EnterExpressionEvaluationContext Unevaluated(
      S, Sema::ExpressionEvaluationContext::Unevaluated);
  Sema::SFINAETrap Trap(S, /*ForValidityCheck=*/true);
  ExprResult Condition = buildExpressionPatternCondition(
      S, Scope, Loc, SubjectProbe, PatternProbe, Kind);
  if (Trap.hasErrorOccurred())
    return ExprError();
  return Condition;
}

static bool isViableExpressionPatternCondition(Sema &S, Scope *Scope,
                                               SourceLocation Loc,
                                               Expr *Subject, Expr *Pattern,
                                               MatchPatternTestKind Kind) {
  return probeExpressionPatternCondition(S, Scope, Loc, Subject, Pattern, Kind)
      .isUsable();
}

static ExprResult buildOpenAlternativeTraitsCall(
    Sema &S, SourceLocation Loc, const AlternativeTraitsInfo &Info,
    QualType SubjectType, StringRef Member, QualType RequestedType,
    Expr *Subject) {
  LookupResult MemberLookup(S, S.PP.getIdentifierInfo(Member), Loc,
                            Sema::LookupOrdinaryName);
  S.LookupQualifiedName(MemberLookup, Info.Record);
  if (MemberLookup.empty()) {
    S.Diag(Loc, diag::err_alternative_traits_member_missing)
        << SubjectType << ("'" + Member + "'").str();
    return ExprError();
  }

  CXXScopeSpec SS;
  SS.MakeTrivial(S.Context, NestedNameSpecifier(Info.Type.getTypePtr()), Loc);
  TemplateArgumentListInfo Args(Loc, Loc);
  Args.addArgument(getTrivialTypeTemplateArgument(S, Loc, RequestedType));
  ExprResult Callee = S.BuildTemplateIdExpr(SS, SourceLocation(), MemberLookup,
                                            /*RequiresADL=*/false, &Args);
  if (Callee.isInvalid())
    return ExprError();
  return S.BuildCallExpr(nullptr, Callee.get(), Loc, Subject, Loc);
}

static void extendMatchSubjectTemporaries(Sema &S, VarDecl *HoldingVar) {
  auto Temporaries =
      std::move(S.currentEvaluationContext().ForRangeLifetimeExtendTemps);
  llvm::erase_if(Temporaries, [&](MaterializeTemporaryExpr *Temporary) {
    return Temporary->getExtendingDecl();
  });
  S.ApplyForRangeOrExpansionStatementLifetimeExtension(HoldingVar, Temporaries);
}

ExprResult Sema::ActOnMatchSubject(Expr *Subject, VarDecl *&HoldingVar,
                                   bool IsFullExpression) {
  if (Subject->getType()->isVoidType())
    return Subject;

  // An unevaluated match has no runtime subject lifetime to preserve. Avoid
  // inventing a variable here, particularly while parsing constraints in a
  // record context where such a declaration would look like a data member.
  if (isUnevaluatedContext())
    return Subject;

  APValue ConstantValue;
  bool IsConstant = !Subject->isValueDependent() &&
                    Subject->isCXX11ConstantExpr(Context, ConstantValue);
  bool MaterializeConstantPrValue =
      IsConstant && Subject->isPRValue() && Subject->getType()->isRecordType();
  if (IsConstant && !MaterializeConstantPrValue &&
      currentEvaluationContext().ForRangeLifetimeExtendTemps.empty())
    return Subject;

  QualType Deduced = Subject->refersToBitField() ? Context.getAutoDeductType()
                     : MaterializeConstantPrValue
                         ? Subject->getType()
                         : Context.getAutoRRefDeductType();
  VarDecl *VD = BuildVarDecl(*this, Subject->getExprLoc(), Deduced, Subject,
                             MaterializeConstantPrValue, IsFullExpression);
  if (VD->isInvalidDecl()) {
    return ExprError();
  }
  HoldingVar = VD;

  extendMatchSubjectTemporaries(*this, HoldingVar);

  ExprResult Ref = BuildDeclRefExpr(
      HoldingVar, HoldingVar->getType().getNonReferenceType(), VK_LValue,
      Subject->getExprLoc());
  if (Ref.isInvalid() || Subject->isLValue())
    return Ref;
  return ImplicitCastExpr::Create(Context, Ref.get()->getType(), CK_NoOp,
                                  Ref.get(), nullptr, VK_XValue,
                                  FPOptionsOverride());
}

bool Sema::isMatchSubjectProductType(QualType Type) const {
  return MatchSubjectProductDecls.contains(
      Type.getNonReferenceType()->getAsCXXRecordDecl());
}

ExprResult Sema::ActOnMatchSubjects(ArrayRef<Expr *> Subjects,
                                    SourceLocation MatchLoc,
                                    VarDecl *&HoldingVar, bool ForceProduct,
                                    bool IsFullExpression) {
  assert((ForceProduct || !Subjects.empty()) &&
         "a source-level match selection requires a subject");
  if (!ForceProduct && Subjects.size() == 1 &&
      !isa<PackExpansionExpr>(Subjects.front()))
    return ActOnMatchSubject(Subjects.front(), HoldingVar, IsFullExpression);

  for (Expr *Subject : Subjects) {
    if (Subject->getType()->isVoidType()) {
      Diag(Subject->getExprLoc(), diag::err_match_multiple_subject_void);
      return ExprError();
    }
  }

  auto *Product = CXXRecordDecl::Create(Context, TagDecl::TagKind::Struct,
                                        CurContext, MatchLoc, MatchLoc,
                                        /*Id=*/nullptr);
  Product->setImplicit();
  MatchSubjectProductDecls.insert(Product);
  Product->startDefinition();
  // References make product formation non-consuming for glvalues. Scalar
  // prvalues are stored directly so a constant product can remain a constant
  // expression. Decomposition restores each field's original value category
  // below.
  for (auto [Index, Subject] : llvm::enumerate(Subjects)) {
    QualType FieldType = Subject->getType();
    bool StorePrValue = Subject->isPRValue() && !FieldType->isRecordType();
    if (!Subject->refersToBitField() && !StorePrValue) {
      FieldType = BuildReferenceType(FieldType, Subject->isLValue(), MatchLoc,
                                     DeclarationName());
      if (FieldType.isNull())
        return ExprError();
    }
    IdentifierInfo *Name =
        &Context.Idents.get(("__match_subject_" + llvm::Twine(Index)).str());
    TypeSourceInfo *TInfo =
        Context.getTrivialTypeSourceInfo(FieldType, MatchLoc);
    auto *Field = FieldDecl::Create(
        Context, Product, MatchLoc, MatchLoc, Name, FieldType, TInfo,
        /*BitWidth=*/nullptr, /*Mutable=*/false, ICIS_NoInit);
    Field->setImplicit();
    Field->setAccess(AS_public);
    Product->addDecl(Field);
  }
  Product->completeDefinition();
  CurContext->addDecl(Product);

  SmallVector<Expr *, 4> Initializers(Subjects);
  ExprResult Init = BuildInitList(MatchLoc, Initializers, MatchLoc,
                                  /*IsExplicit=*/true);
  if (Init.isInvalid())
    return ExprError();
  QualType ProductType = Context.getCanonicalTagType(Product);
  HoldingVar = BuildVarDecl(*this, MatchLoc, ProductType, Init.get(),
                            /*IsConstexpr=*/false, IsFullExpression);
  if (HoldingVar->isInvalidDecl())
    return ExprError();
  APValue ConstantValue;
  if (!HoldingVar->getInit()->isValueDependent() &&
      HoldingVar->getInit()->isCXX11ConstantExpr(Context, ConstantValue))
    HoldingVar->setConstexpr(true);

  extendMatchSubjectTemporaries(*this, HoldingVar);

  ExprResult Ref =
      BuildDeclRefExpr(HoldingVar, ProductType, VK_LValue, MatchLoc);
  if (Ref.isInvalid())
    return ExprError();
  return ImplicitCastExpr::Create(Context, ProductType, CK_NoOp, Ref.get(),
                                  nullptr, VK_XValue, FPOptionsOverride());
}

namespace {

static void forEachPatternDeclaration(
    MatchPattern *Pattern,
    llvm::function_ref<void(MatchPattern *, VarDecl *)> Callback) {
  if (!Pattern)
    return;
  if (auto *P = dyn_cast<DeclarationPattern>(Pattern)) {
    Callback(P, P->getDeclaration());
    return;
  }
  for (MatchPattern *Child : Pattern->children())
    forEachPatternDeclaration(Child, Callback);
}

static bool shouldDeferAlternativeProjection(
    const AlternativePattern *Pattern,
    const Sema::MatchPatternCheckingContext *CheckingContext) {
  return CheckingContext && CheckingContext->isDeferring() &&
         Pattern->requiresTemplateRegion();
}

static bool isNonTriviallyMoveInitialized(const VarDecl *Declaration) {
  if (Declaration->isInvalidDecl() || !Declaration->hasInit())
    return false;

  const Expr *Init = Declaration->getInit();
  while (true) {
    Init = Init->IgnoreParens();
    if (const auto *E = dyn_cast<ExprWithCleanups>(Init))
      Init = E->getSubExpr();
    else if (const auto *E = dyn_cast<CXXBindTemporaryExpr>(Init))
      Init = E->getSubExpr();
    else if (const auto *E = dyn_cast<MaterializeTemporaryExpr>(Init))
      Init = E->getSubExpr();
    else if (const auto *E = dyn_cast<ArrayInitLoopExpr>(Init))
      Init = E->getSubExpr();
    else
      break;
  }

  const auto *Construct = dyn_cast<CXXConstructExpr>(Init);
  return Construct && Construct->getConstructor()->isMoveConstructor() &&
         !Construct->getConstructor()->isTrivial();
}

static void collectAndPatternLeftDeclarations(
    MatchPattern *Pattern,
    llvm::SmallPtrSetImpl<const VarDecl *> &Declarations) {
  if (auto *And = dyn_cast<AndPattern>(Pattern)) {
    for (MatchPattern *Conjunct : And->conjuncts().drop_back())
      forEachPatternDeclaration(Conjunct,
                                [&](MatchPattern *, VarDecl *Declaration) {
                                  Declarations.insert(Declaration);
                                });
  }
  for (MatchPattern *Child : Pattern->children())
    collectAndPatternLeftDeclarations(Child, Declarations);
}

} // namespace

void Sema::CheckAndMatchPattern(MatchPattern *Pattern) {
  llvm::SmallPtrSet<const VarDecl *, 8> Declarations;
  collectAndPatternLeftDeclarations(Pattern, Declarations);
  forEachPatternDeclaration(
      Pattern, [&](MatchPattern *P, VarDecl *Declaration) {
        if (Declarations.contains(Declaration) &&
            isNonTriviallyMoveInitialized(Declaration))
          Diag(P->getBeginLoc(), diag::err_and_pattern_declaration_move)
              << Declaration->getType();
      });
}

void Sema::CheckGuardedMatchPattern(MatchPattern *Pattern) {
  llvm::SmallPtrSet<const VarDecl *, 8> AndLeftDeclarations;
  collectAndPatternLeftDeclarations(Pattern, AndLeftDeclarations);
  forEachPatternDeclaration(
      Pattern, [&](MatchPattern *P, VarDecl *Declaration) {
        if (!AndLeftDeclarations.contains(Declaration) &&
            isNonTriviallyMoveInitialized(Declaration))
          Diag(P->getBeginLoc(), diag::err_guarded_declaration_pattern_move)
              << Declaration->getType();
      });
}

StmtResult Sema::ActOnMatchExprHandler(TypeLoc OrigResultType, QualType &RetTy,
                                       ExprResult ER) {
  if (ER.isInvalid()) {
    return StmtError();
  }
  Expr *E = ER.get();
  SourceLocation Loc = E->getBeginLoc();
  if (E->isTypeDependent() || RetTy->isDependentType()) {
    if (OrigResultType.getType()->getContainedAutoType())
      RetTy = Context.DependentTy;
    return E;
  }
  if (isa<CXXThrowExpr>(E->IgnoreParenImpCasts())) {
    if (ER.isInvalid())
      return StmtError();
    return ER.get();
  }
  if (const AutoType *AT = RetTy->getContainedAutoType()) {
    QualType Deduced;
    if (DeduceAutoTypeFromExpr(OrigResultType, Loc, E, Deduced, AT,
                               AutoTypeDeductionContext::MatchHandler)) {
      return StmtError();
    }
    RetTy = Deduced;
  }
  if (RetTy->isVoidType()) {
    ExprResult Result = E;
    Result = IgnoredValueConversions(Result.get());
    if (Result.isInvalid())
      return StmtError();
    E = Result.get();
    E = ImpCastExprToType(E, Context.VoidTy, CK_ToVoid).get();
  }
  Sema::NamedReturnInfo NRInfo = getNamedReturnInfo(E);
  auto Entity = InitializedEntity::InitializeMatchExprResult(Loc, RetTy);
  ER = PerformMoveOrCopyInitialization(Entity, NRInfo, E);
  if (ER.isInvalid())
    return StmtError();
  E = ER.get();
  CheckReturnValExpr(E, RetTy, Loc);
  ER = ActOnFinishFullExpr(E, Loc, /*DiscardedValue=*/false);
  if (ER.isInvalid())
    return StmtError();
  return ER.get();
}

bool Sema::ActOnMatchVoidHandler(TypeLoc OrigResultType, QualType &RetTy,
                                 SourceLocation Loc) {
  // Give fallthrough statement handlers the same result deduction behavior as
  // a void expression handler such as `do {}`.
  ExprResult VoidExpr =
      new (Context) CXXScalarValueInitExpr(Context.VoidTy, nullptr, Loc);
  return ActOnMatchExprHandler(OrigResultType, RetTy, VoidExpr).isInvalid();
}

ExprResult
Sema::ActOnMatchTestExpr(VarDecl *HoldingVar, Expr *Subject,
                         SourceLocation MatchLoc, MatchPattern *Pattern,
                         MatchPatternInstantiation *Instantiation,
                         SourceLocation IfLoc, MatchGuard Guard,
                         bool PatternIsIrrefutable, bool NeedsCaseInstantiation,
                         ArrayRef<MatchTestInstantiation> Instantiations) {
  // Hidden subjects and pattern bindings belong to the containing
  // full-expression.
  Cleanup.setExprNeedsCleanups(true);
  return new (Context) MatchTestExpr(
      Context, HoldingVar, Subject, MatchLoc, Pattern, Instantiation, IfLoc,
      Guard, PatternIsIrrefutable, NeedsCaseInstantiation, Instantiations,
      isMatchSubjectProductType(Subject->getType()));
}

ExprResult Sema::ActOnCaseConditionExpr(
    VarDecl *HoldingVar, Expr *Subject, SourceLocation CaseLoc,
    MatchPattern *Pattern, MatchPatternInstantiation *Instantiation,
    bool PatternIsIrrefutable, bool NeedsCaseInstantiation,
    ArrayRef<MatchTestInstantiation> Instantiations,
    bool IsPatternDeclaration) {
  return new (Context) CaseConditionExpr(
      Context, HoldingVar, Subject, CaseLoc, Pattern, Instantiation,
      PatternIsIrrefutable, NeedsCaseInstantiation, Instantiations,
      IsPatternDeclaration);
}

ExprResult Sema::BuildCaseConditionAnd(SourceLocation AndLoc, Expr *LHS,
                                       Expr *RHS) {
  ExprResult ConvertedLHS = CheckBooleanCondition(AndLoc, LHS);
  ExprResult ConvertedRHS = CheckBooleanCondition(AndLoc, RHS);
  if (ConvertedLHS.isInvalid() || ConvertedRHS.isInvalid())
    return ExprError();

  LHS = ConvertedLHS.get();
  RHS = ConvertedRHS.get();
  if (LHS->isTypeDependent() || RHS->isTypeDependent())
    return BinaryOperator::Create(Context, LHS, RHS, BO_LAnd, Context.BoolTy,
                                  VK_PRValue, OK_Ordinary, AndLoc,
                                  CurFPFeatureOverrides());
  return CreateBuiltinBinOp(AndLoc, BO_LAnd, LHS, RHS);
}

ExprResult Sema::AttachMatchTestCondition(CaseConditionExpr *E, Stmt *Handler,
                                          Expr *Increment) {
  assert(E->getInstantiations().size() == 1 &&
         E->isDirectInstantiation(E->getInstantiations().front()) &&
         !E->hasConditionInstantiations() &&
         "expected an unattached direct condition");

  MatchTestInstantiation Instantiation = E->getInstantiations().front();
  Instantiation.Handler = Handler;
  Instantiation.Increment = Increment;
  ExprResult Result = ActOnCaseConditionExpr(
      E->getHoldingVar(), E->getSubject(), E->getMatchLoc(), E->getPattern(),
      E->getPatternInstantiation(), E->isPatternIrrefutable(),
      /*NeedsCaseInstantiation=*/false, ArrayRef(Instantiation),
      E->isPatternDeclaration());
  if (Result.isUsable())
    cast<MatchTestExpr>(Result.get())->setSourceForm(Context, E);
  return Result;
}

bool Sema::CheckPatternDeclarationScope(Scope *S,
                                        ArrayRef<Decl *> Declarations) {
  bool Invalid = false;
  SmallVector<NamedDecl *, 4> PriorDeclarations;
  for (Decl *D : Declarations) {
    auto *New = dyn_cast<NamedDecl>(D);
    if (!New || !New->getDeclName())
      continue;

    LookupResult Previous(*this, New->getDeclName(), New->getLocation(),
                          LookupOrdinaryName, forRedeclarationInCurContext());
    LookupName(Previous, S);
    FilterLookupForScope(Previous, CurContext, S,
                         /*ConsiderLinkage=*/false,
                         /*AllowInlineNamespace=*/false);
    if (Previous.isSingleTagDecl())
      Previous.clear();

    // C++ placeholder variables can be repeated in the same scope, but a
    // function parameter named `_` is not a placeholder variable.
    if (New->isPlaceholderVar(LangOpts) &&
        llvm::none_of(Previous,
                      [](NamedDecl *D) { return isa<ParmVarDecl>(D); })) {
      PriorDeclarations.push_back(New);
      continue;
    }

    NamedDecl *Old =
        Previous.empty() ? nullptr : Previous.getRepresentativeDecl();
    if (!Old) {
      auto I = llvm::find_if(PriorDeclarations, [&](NamedDecl *D) {
        return D->getDeclName() == New->getDeclName();
      });
      if (I != PriorDeclarations.end())
        Old = *I;
    }
    if (!Old) {
      PriorDeclarations.push_back(New);
      continue;
    }
    Diag(New->getLocation(), diag::err_redefinition) << New->getDeclName();
    Diag(Old->getLocation(), diag::note_previous_definition);
    New->setInvalidDecl();
    Invalid = true;
    PriorDeclarations.push_back(New);
  }
  return Invalid;
}

bool Sema::CheckPatternDeclarationElse(Stmt *Else, SourceLocation ElseLoc) {
  CFG::BuildOptions Options;
  Options.DoExpressionBody = true;
  Options.PruneTriviallyFalseEdges = true;
  Options.AddEHEdges = false;

  std::unique_ptr<CFG> Cfg =
      CFG::buildCFG(/*D=*/nullptr, Else, &Context, Options);
  if (!Cfg) {
    Diag(ElseLoc, diag::err_pattern_declaration_else_fallthrough);
    return true;
  }

  llvm::BitVector Live(Cfg->getNumBlockIDs());
  reachable_code::ScanReachableFromBlock(&Cfg->getEntry(), Live);

  CFGBlock::FilterOptions Filter;
  Filter.IgnoreDefaultsWithCoveredEnums = 1;
  for (CFGBlock::filtered_pred_iterator I =
           Cfg->getExit().filtered_pred_start_end(Filter);
       I.hasMore(); ++I) {
    const CFGBlock &Block = **I;
    if (!Live[Block.getBlockID()] || Block.hasNoReturnElement())
      continue;

    if (const Stmt *Terminator = Block.getTerminatorStmt())
      if (isa<CXXTryStmt>(Terminator))
        continue;

    CFGBlock::const_reverse_iterator RI = Block.rbegin(), RE = Block.rend();
    for (; RI != RE; ++RI)
      if (RI->getAs<CFGStmt>())
        break;

    if (RI != RE) {
      const Stmt *Last = RI->castAs<CFGStmt>().getStmt();
      if (isa<ReturnStmt, CoreturnStmt, CXXThrowExpr>(Last))
        continue;
    }

    if (!llvm::is_contained(Block.succs(), &Cfg->getExit()))
      continue;
    Diag(ElseLoc, diag::err_pattern_declaration_else_fallthrough);
    return true;
  }
  return false;
}

std::optional<Sema::MatchExhaustivenessResult>
Sema::GetPatternDeclarationExhaustiveness(CaseConditionExpr *Condition) {
  MatchCase SourceCase{Condition->getPattern(),
                       /*IfLoc=*/{},
                       /*Guard=*/{},
                       /*Handler=*/nullptr,
                       /*MaybeUseful=*/false,
                       Condition->getPatternInstantiation(),
                       /*Attributes=*/{},
                       /*NotReturnLoc=*/{}};
  SmallVector<MatchCaseInstantiation, 4> Instantiations;
  for (const MatchTestInstantiation &Instantiation :
       Condition->getInstantiations())
    Instantiations.push_back(
        {Instantiation.Pattern, Instantiation.IfLoc, Instantiation.Guard,
         /*Handler=*/nullptr,
         /*CaseIndex=*/0, Instantiation.PatternInstantiation,
         /*Attributes=*/{},
         /*NotReturnLoc=*/{}});
  return CheckMatchExhaustiveness(
      Condition->getSubject(), ArrayRef(SourceCase), Instantiations,
      /*DiagnoseExhaustiveness=*/false,
      /*UseResolvedInstantiationDependentPatterns=*/true);
}

ExprResult Sema::ActOnMatchSelectExpr(
    Stmt *InitStmt, VarDecl *HoldingVar, Expr *Subject, SourceLocation MatchLoc,
    bool IsConstexpr, bool IsStatement, TypeLoc OrigResultType, QualType RetTy,
    ArrayRef<Stmt *> Preamble, SmallVectorImpl<MatchCase> &SourceCases,
    SourceRange Braces, bool ExpandDeferredCases,
    std::optional<ArrayRef<MatchCaseInstantiation>> Instantiations,
    MatchUsefulnessContext *UsefulnessContext) {
  if (ExpandDeferredCases) {
    auto *E = MatchSelectExpr::Create(
        Context, InitStmt, HoldingVar, Subject, MatchLoc, IsConstexpr,
        IsStatement, isMatchSubjectProductType(Subject->getType()),
        /*IsFullyCovered=*/false, OrigResultType, RetTy, Preamble, SourceCases,
        {}, Braces);
    if (CurContext->isDependentContext())
      return E;
    return ExpandDeferredMatchExpr(E);
  }

  SmallVector<MatchCaseInstantiation, 32> DirectInstantiations;
  if (!Instantiations) {
    DirectInstantiations.reserve(SourceCases.size());
    for (auto [Index, Case] : llvm::enumerate(SourceCases))
      DirectInstantiations.push_back(Case.getDirectInstantiation(Index));
    Instantiations = ArrayRef(DirectInstantiations);
  }

  if (const AutoType *AT = RetTy->getContainedAutoType();
      AT && !AT->isDeduced())
    RetTy = Context.VoidTy;

  bool IsFullyCovered = false;
  std::optional<MatchExhaustivenessResult> Exhaustiveness =
      UsefulnessContext
          ? FinalizeMatchUsefulness(*UsefulnessContext, Subject, SourceCases)
          : CheckMatchExhaustiveness(Subject, SourceCases, *Instantiations);
  if (Exhaustiveness)
    IsFullyCovered = Exhaustiveness->IsFullyCovered;
  return MatchSelectExpr::Create(
      Context, InitStmt, HoldingVar, Subject, MatchLoc, IsConstexpr,
      IsStatement, isMatchSubjectProductType(Subject->getType()),
      IsFullyCovered, OrigResultType, RetTy, Preamble, SourceCases,
      *Instantiations, Braces);
}

ArrayRef<const Attr *> Sema::ActOnMatchCaseAttributes(
    const ParsedAttributes &Attributes, Stmt *Handler) {
  if (Attributes.empty())
    return {};

  SmallVector<const Attr *, 4> SemanticAttributes;
  ProcessStmtAttributes(Handler, Attributes, SemanticAttributes);
  for (const Attr *A : SemanticAttributes) {
    if (A->getKind() != attr::MustTail)
      continue;
    if (!checkAndRewriteMustTailAttr(Handler, *A))
      return {};
    setFunctionHasMustTail();
  }

  const Attr **Storage =
      Context.Allocate<const Attr *>(SemanticAttributes.size());
  llvm::copy(SemanticAttributes, Storage);
  return {Storage, SemanticAttributes.size()};
}

ActionResult<MatchPattern *>
Sema::ActOnWildcardPattern(SourceLocation Loc, bool IsPackExpansion) {
  return new (Context) WildcardPattern(Loc, IsPackExpansion);
}

static bool checkPatternConstantExpression(Sema &S, Expr *E) {
  return buildConstantPatternValue(S, E, /*Diagnose=*/true).isInvalid();
}

ActionResult<MatchPattern *>
Sema::ActOnExpressionPattern(Expr *E, bool IsPackExpansion) {
  return new (Context) ExpressionPattern(E, IsPackExpansion);
}

ActionResult<MatchPattern *>
Sema::ActOnRangePattern(Expr *Lower, SourceLocation EllipsisLoc, Expr *Upper) {
  return new (Context) RangePattern(Lower, EllipsisLoc, Upper);
}

bool Sema::CheckConstantExpressionPatterns(MatchPattern *Pattern) {
  if (auto *Expression = dyn_cast<ExpressionPattern>(Pattern))
    return checkPatternConstantExpression(*this, Expression->getExpr());
  if (auto *Range = dyn_cast<RangePattern>(Pattern)) {
    bool Invalid =
        buildConstantRangeEndpoint(*this, Range->getLower()).isInvalid();
    Invalid |= buildConstantRangeEndpoint(*this, Range->getUpper()).isInvalid();
    return Invalid;
  }

  bool Invalid = false;
  for (MatchPattern *Child : Pattern->children())
    Invalid |= CheckConstantExpressionPatterns(Child);
  return Invalid;
}

ActionResult<MatchPattern *> Sema::ActOnParenPattern(SourceRange Parens,
                                                     MatchPattern *SubPattern) {
  return new (Context) ParenPattern(Parens, SubPattern);
}

ActionResult<MatchPattern *>
Sema::ActOnDeclarationPattern(VarDecl *Declaration, SourceRange WrittenRange,
                              VarDecl *PackSourceDeclaration) {
  if (Declaration->isParameterPack()) {
    const auto *Pack = cast<PackExpansionType>(Declaration->getType());
    if (Pack->getPattern()->getContainedAutoType()) {
      // The element type is dependent, but does not introduce a type pack.
      // Each element is later deduced from the declaration's type as written.
      Declaration->setType(Context.getPackExpansionType(
          SubstAutoTypeDependent(Pack->getPattern()), Pack->getNumExpansions(),
          /*ExpectPackInType=*/false));
    }
  }
  return new (Context)
      DeclarationPattern(Declaration, WrittenRange, PackSourceDeclaration);
}

ActionResult<MatchPattern *> Sema::ActOnTypePattern(TypeSourceInfo *TInfo) {
  return new (Context) TypePattern(TInfo);
}

static QualType getDeclarationPatternPackType(MatchPattern *Pattern) {
  Pattern = Pattern->IgnoreParens();
  if (auto *Declaration = dyn_cast<DeclarationPattern>(Pattern)) {
    VarDecl *Variable = Declaration->getDeclaration();
    if (Variable->isParameterPack())
      return Variable->getType();
  }
  if (auto *Type = dyn_cast<TypePattern>(Pattern))
    if (isa<PackExpansionType>(Type->getType()))
      return Type->getType();
  return {};
}

static bool isArityInferredDecompositionPack(MatchPattern *Pattern) {
  if (QualType Type = getDeclarationPatternPackType(Pattern); !Type.isNull()) {
    QualType PackPattern = cast<PackExpansionType>(Type)->getPattern();
    return !PackPattern->containsUnexpandedParameterPack() &&
           PackPattern->getContainedAutoType();
  }
  Pattern = Pattern->IgnoreParens();
  if (auto *Wildcard = dyn_cast<WildcardPattern>(Pattern))
    return Wildcard->isPackExpansion();
  return false;
}

static bool isDecompositionPatternPack(MatchPattern *Pattern) {
  if (!getDeclarationPatternPackType(Pattern).isNull() ||
      isArityInferredDecompositionPack(Pattern))
    return true;
  if (auto *Expression = dyn_cast<ExpressionPattern>(Pattern->IgnoreParens()))
    return Expression->isPackExpansion();
  return false;
}

ActionResult<MatchPattern *>
Sema::ActOnAndPattern(ArrayRef<MatchPattern *> Conjuncts,
                      ArrayRef<SourceLocation> AndLocs) {
  for (MatchPattern *Conjunct : Conjuncts) {
    if (!isDecompositionPatternPack(Conjunct))
      continue;
    Diag(Conjunct->getBeginLoc(), diag::err_decomp_pattern_pack_in_or_pattern);
    for (MatchPattern *Pattern : Conjuncts)
      DiscardUninitializedMatchPatternDeclarations(Pattern);
    return true;
  }

  MatchPattern **ConjunctStorage =
      Context.Allocate<MatchPattern *>(Conjuncts.size());
  llvm::copy(Conjuncts, ConjunctStorage);
  SourceLocation *LocationStorage =
      Context.Allocate<SourceLocation>(AndLocs.size());
  llvm::copy(AndLocs, LocationStorage);
  return new (Context) AndPattern({ConjunctStorage, Conjuncts.size()},
                                  {LocationStorage, AndLocs.size()});
}

ActionResult<MatchPattern *>
Sema::ActOnOrPattern(ArrayRef<MatchPattern *> Alternatives,
                     ArrayRef<SourceLocation> OrLocs) {
  for (MatchPattern *Alternative : Alternatives) {
    if (!isDecompositionPatternPack(Alternative))
      continue;
    Diag(Alternative->getBeginLoc(),
         diag::err_decomp_pattern_pack_in_or_pattern);
    for (MatchPattern *Pattern : Alternatives)
      DiscardUninitializedMatchPatternDeclarations(Pattern);
    return true;
  }

  SmallVector<ValueDecl *, 4> ExpectedBindings;
  visitMatchPatternBindings(
      Alternatives.front(), nullptr,
      [&](ValueDecl *Binding) { ExpectedBindings.push_back(Binding); });
  SmallVector<QualType, 4> InterfaceTypes;
  InterfaceTypes.reserve(ExpectedBindings.size());
  for (ValueDecl *Binding : ExpectedBindings) {
    QualType Type = Binding->getType();
    InterfaceTypes.push_back(Binding->isParameterPack() || Type.isNull() ||
                                     Type->isUndeducedType()
                                 ? QualType()
                                 : Type);
  }
  for (MatchPattern *Alternative : Alternatives.drop_front()) {
    SmallVector<ValueDecl *, 4> ActualBindings;
    visitMatchPatternBindings(Alternative, nullptr, [&](ValueDecl *Binding) {
      ActualBindings.push_back(Binding);
    });
    bool SameInterface = ExpectedBindings.size() == ActualBindings.size();
    if (SameInterface)
      for (auto [Expected, Actual] :
           llvm::zip(ExpectedBindings, ActualBindings))
        SameInterface &=
            Expected->getDeclName() == Actual->getDeclName() &&
            Expected->isParameterPack() == Actual->isParameterPack();
    if (!SameInterface) {
      Diag(Alternative->getBeginLoc(), diag::err_or_pattern_binding_mismatch);
      Diag(Alternatives.front()->getBeginLoc(),
           diag::note_or_pattern_binding_interface);
      for (MatchPattern *Pattern : Alternatives)
        DiscardUninitializedMatchPatternDeclarations(Pattern);
      return true;
    }
    for (auto [I, Actual] : llvm::enumerate(ActualBindings))
      if (InterfaceTypes[I].isNull() || Actual->getType().isNull() ||
          Actual->getType()->isUndeducedType() ||
          !Context.hasSameType(InterfaceTypes[I], Actual->getType()))
        InterfaceTypes[I] = QualType();
  }

  MatchPattern **AlternativeStorage =
      Context.Allocate<MatchPattern *>(Alternatives.size());
  llvm::copy(Alternatives, AlternativeStorage);
  SourceLocation *LocationStorage =
      Context.Allocate<SourceLocation>(OrLocs.size());
  llvm::copy(OrLocs, LocationStorage);
  VarDecl **BindingStorage =
      Context.Allocate<VarDecl *>(ExpectedBindings.size());
  for (auto [I, Binding] : llvm::enumerate(ExpectedBindings)) {
    QualType InterfaceType = InterfaceTypes[I];
    if (InterfaceType.isNull())
      InterfaceType = Context.DependentTy;
    if (Binding->isParameterPack())
      InterfaceType = Context.getPackExpansionType(
          Context.DependentTy, std::nullopt, /*ExpectPackInType=*/false);
    TypeSourceInfo *TInfo =
        Context.getTrivialTypeSourceInfo(InterfaceType, Binding->getLocation());
    auto *Interface = VarDecl::Create(
        Context, CurContext, Binding->getBeginLoc(), Binding->getLocation(),
        Binding->getIdentifier(), InterfaceType, TInfo, SC_None);
    if (Binding->hasAttrs())
      Interface->setAttrs(Binding->getAttrs());
    BindingStorage[I] = Interface;
  }
  return new (Context) OrPattern({AlternativeStorage, Alternatives.size()},
                                 {LocationStorage, OrLocs.size()},
                                 {BindingStorage, ExpectedBindings.size()});
}

ActionResult<MatchPattern *>
Sema::ActOnBracedAlternativePattern(SourceRange Braces,
                                    MatchPattern *SubPattern) {
  return new (Context) AlternativePattern(Braces, SubPattern);
}

ActionResult<MatchPattern *> Sema::ActOnNamedAlternativePattern(
    SourceRange Braces, SourceRange NameRange, IdentifierInfo *Name,
    SourceLocation ColonLoc, MatchPattern *SubPattern) {
  return new (Context)
      AlternativePattern(Braces, NameRange, Name, ColonLoc, SubPattern);
}

ActionResult<MatchPattern *> Sema::ActOnParameterizedNamedAlternativePattern(
    SourceRange Braces, SourceRange NameRange, IdentifierInfo *Name,
    MatchPattern *Argument, SourceLocation ColonLoc, MatchPattern *SubPattern) {
  return new (Context) AlternativePattern(Braces, NameRange, Name, Argument,
                                          ColonLoc, SubPattern);
}

ActionResult<MatchPattern *> Sema::ActOnSelectedAlternativePattern(
    SourceRange Braces, MatchPattern *Selector, SourceLocation ColonLoc,
    MatchPattern *SubPattern) {
  return new (Context)
      AlternativePattern(Braces, Selector, ColonLoc, SubPattern);
}

ActionResult<MatchPattern *> Sema::ActOnTypeConstraintAlternativePattern(
    SourceRange Braces, SourceRange ConstraintRange,
    ConceptReference *Constraint, SourceLocation ColonLoc,
    MatchPattern *SubPattern) {
  return new (Context) AlternativePattern(Braces, ConstraintRange, Constraint,
                                          ColonLoc, SubPattern);
}

ActionResult<MatchPattern *>
Sema::ActOnEmptyAlternativePattern(SourceRange Braces) {
  return new (Context) AlternativePattern(Braces);
}

ActionResult<MatchPattern *>
Sema::ActOnDecompositionPattern(ArrayRef<MatchPattern *> Patterns,
                                SourceRange Squares) {
  MatchPattern *Pack = nullptr;
  for (MatchPattern *Pattern : Patterns) {
    if (QualType Type = getDeclarationPatternPackType(Pattern); !Type.isNull()) {
      QualType PackPattern = cast<PackExpansionType>(Type)->getPattern();
      if (!PackPattern->containsUnexpandedParameterPack() &&
          !PackPattern->getContainedAutoType()) {
        Diag(Pattern->getBeginLoc(),
             diag::err_decomp_pattern_concrete_declaration_pack);
        for (MatchPattern *P : Patterns)
          DiscardUninitializedMatchPatternDeclarations(P);
        return true;
      }
    }
    if (!isArityInferredDecompositionPack(Pattern))
      continue;
    if (Pack) {
      Diag(Pattern->getBeginLoc(), diag::err_decomp_pattern_multiple_packs);
      Diag(Pack->getBeginLoc(), diag::note_previous_ellipsis);
      for (MatchPattern *P : Patterns)
        DiscardUninitializedMatchPatternDeclarations(P);
      return true;
    }
    Pack = Pattern;
  }
  return DecompositionPattern::Create(Context, Patterns, Squares);
}

MatchProjection::ProjectionKind ProjectionKey::getProjectionKind() const {
  switch (Op) {
  case ProjectionOperation::ClosedAlternative:
  case ProjectionOperation::EmptyAlternative:
  case ProjectionOperation::AdvertisedValue:
  case ProjectionOperation::OpenEmpty:
  case ProjectionOperation::OpenCast:
  case ProjectionOperation::OpenInit:
    return MatchProjection::AlternativeProjection;
  case ProjectionOperation::DynamicCast:
    return MatchProjection::CastProjection;
  case ProjectionOperation::Decomposition:
    return MatchProjection::DecompositionProjection;
  case ProjectionOperation::RangeDecomposition:
    return MatchProjection::RangeDecompositionProjection;
  case ProjectionOperation::RangeElement:
  case ProjectionOperation::RangeSuffixElement:
    return MatchProjection::RangeElementProjection;
  }
  llvm_unreachable("unknown projection operation");
}

static MatchProjection *
findMatchProjection(Sema::MatchPatternCheckingContext *CheckingContext,
                    const Expr *Subject, ProjectionKey Key) {
  if (!CheckingContext)
    return nullptr;
  for (const Sema::MatchProjectionCache::Entry &Entry :
       CheckingContext->Projections.Entries) {
    if (Entry.Subject == Subject && Entry.CacheKey == Key &&
        Entry.Path == CheckingContext->CurrentProjectionPath)
      return Entry.Projection;
  }
  return nullptr;
}

static MatchProjection *
createMatchProjection(Sema &S,
                      Sema::MatchPatternCheckingContext *CheckingContext,
                      const Expr *Subject, ProjectionKey Key) {
  auto *Projection = new (S.Context) MatchProjection(Key.getProjectionKind());
  if (CheckingContext)
    CheckingContext->Projections.Entries.push_back(
        {Subject, Projection, Key, CheckingContext->CurrentProjectionPath,
         CheckingContext->CurrentDiscriminatorPath});
  return Projection;
}

static MatchProjection *findAlternativeHoldingProjection(
    Sema::MatchPatternCheckingContext *CheckingContext, const Expr *Subject) {
  if (!CheckingContext)
    return nullptr;
  for (const Sema::MatchProjectionCache::Entry &Entry :
       CheckingContext->Projections.Entries) {
    if (Entry.Subject == Subject &&
        Entry.Projection->getKind() == MatchProjection::AlternativeProjection &&
        Entry.DiscriminatorPath == CheckingContext->CurrentDiscriminatorPath)
      return Entry.Projection;
  }
  return nullptr;
}

static MatchProjection *findAlternativeDiscriminatorProjection(
    Sema &S, Sema::MatchPatternCheckingContext *CheckingContext,
    const Expr *Subject, QualType TraitsType) {
  if (!CheckingContext)
    return nullptr;
  for (const Sema::MatchProjectionCache::Entry &Entry :
       CheckingContext->Projections.Entries) {
    if (Entry.Subject == Subject &&
        Entry.Projection->getKind() == MatchProjection::AlternativeProjection &&
        Entry.DiscriminatorPath == CheckingContext->CurrentDiscriminatorPath &&
        !Entry.CacheKey.Type.isNull() &&
        S.Context.hasSameType(Entry.CacheKey.Type, TraitsType))
      return Entry.Projection;
  }
  return nullptr;
}

static Expr *asValueKind(Sema &S, Expr *E, ExprValueKind ValueKind) {
  if (ValueKind == VK_LValue)
    return E;
  return ImplicitCastExpr::Create(S.Context, E->getType(), CK_NoOp, E, nullptr,
                                  ValueKind, FPOptionsOverride());
}

static ExprResult
buildAlternativeHoldingRef(Sema &S, SourceLocation Loc, Expr *Subject,
                           MatchProjection *Projection,
                           Sema::MatchPatternCheckingContext *CheckingContext,
                           ExprValueKind ValueKind = VK_LValue) {
  VarDecl *HoldingVar = Projection->getHoldingVar();
  if (!HoldingVar) {
    MatchProjection *Shared =
        findAlternativeHoldingProjection(CheckingContext, Subject);
    HoldingVar = Shared ? Shared->getHoldingVar() : nullptr;
    if (!HoldingVar)
      HoldingVar =
          BuildVarDecl(S, Loc, S.Context.getAutoRRefDeductType(), Subject);
    if (HoldingVar->isInvalidDecl())
      return ExprError();
    Projection->setHoldingVar(HoldingVar);
  }
  Expr *Ref = S.BuildDeclRefExpr(
      HoldingVar, HoldingVar->getType().getNonReferenceType(), VK_LValue, Loc);
  return asValueKind(S, Ref, ValueKind);
}

static ExprResult buildMatchProjectionCondition(Sema &S,
                                                MatchProjection *Projection,
                                                SourceLocation Loc,
                                                Expr *RawCondition) {
  VarDecl *ConditionVar =
      BuildVarDecl(S, Loc, S.Context.getAutoDeductType(), RawCondition);
  if (ConditionVar->isInvalidDecl())
    return ExprError();
  Projection->setConditionVar(ConditionVar);
  Expr *ConditionRef =
      S.BuildDeclRefExpr(ConditionVar, S.Context.BoolTy, VK_LValue, Loc);
  ExprResult Condition = S.CheckBooleanCondition(Loc, ConditionRef);
  if (Condition.isUsable())
    Projection->setConditionExpr(Condition.get());
  return Condition;
}

static ExprResult buildMatchProjectionValue(
    Sema &S, MatchProjection *Projection, SourceLocation Loc, Expr *Value,
    ExprValueKind ValueKind,
    MatchProjection::ValueSource Source = MatchProjection::ValueSource::Subject,
    QualType BindingType = {}) {
  if (BindingType.isNull())
    BindingType = Value->refersToBitField() ? S.Context.getAutoDeductType()
                                            : S.Context.getAutoRRefDeductType();
  VarDecl *ProjectedVar = BuildVarDecl(S, Loc, BindingType, Value);
  if (ProjectedVar->isInvalidDecl())
    return ExprError();
  Projection->setProjectedVar(ProjectedVar);
  Expr *Ref = S.BuildDeclRefExpr(ProjectedVar,
                                 ProjectedVar->getType().getNonReferenceType(),
                                 VK_LValue, Loc);
  Ref = asValueKind(S, Ref, ValueKind);
  Projection->setProjectedExpr(Ref, Source);
  return Ref;
}

static bool initializeAlternativeStateProjection(
    Sema &S, SourceLocation Loc, Expr *Subject,
    const AlternativeTraitsInfo &Traits, ArrayRef<unsigned> Selected,
    MatchProjection *Projection,
    Sema::MatchPatternCheckingContext *CheckingContext) {
  assert(!Selected.empty() && "alternative state condition has no states");

  MatchProjection *SharedDiscriminator = findAlternativeDiscriminatorProjection(
      S, CheckingContext, Subject, Traits.Type);
  ExprResult HoldingRef =
      buildAlternativeHoldingRef(S, Loc, Subject, Projection, CheckingContext);
  if (HoldingRef.isInvalid())
    return true;

  if (SharedDiscriminator && SharedDiscriminator != Projection)
    Projection->setIntermediateVar(SharedDiscriminator->getIntermediateVar());
  VarDecl *IndexVar = Projection->getIntermediateVar();
  if (!IndexVar) {
    ExprResult IndexCall =
        buildAlternativeTraitsCall(S, Loc, Traits, "index", HoldingRef.get());
    if (IndexCall.isInvalid())
      return true;
    if (!IndexCall.get()->isInstantiationDependent() &&
        S.canThrow(IndexCall.get()) != CT_Cannot) {
      S.Diag(Loc, diag::err_alternative_traits_index_not_noexcept)
          << Subject->getType().getNonReferenceType().getUnqualifiedType();
      return true;
    }
    IndexVar =
        BuildVarDecl(S, Loc, S.Context.getAutoDeductType(), IndexCall.get());
    if (IndexVar->isInvalidDecl())
      return true;
    Projection->setIntermediateVar(IndexVar);
  }
  Expr *IndexRef = S.BuildDeclRefExpr(
      IndexVar, IndexVar->getType().getNonReferenceType(), VK_LValue, Loc);

  ExprResult RawCondition;
  for (unsigned I : Selected) {
    ExprResult Target = buildAlternativeStateValue(S, Loc, Traits.IndexType, I);
    if (Target.isInvalid())
      return true;
    ExprResult Equal =
        S.ActOnBinOp(S.getCurScope(), Loc, tok::TokenKind::equalequal, IndexRef,
                     Target.get());
    if (Equal.isInvalid())
      return true;
    RawCondition =
        RawCondition.isUnset()
            ? Equal
            : S.ActOnBinOp(S.getCurScope(), Loc, tok::TokenKind::pipepipe,
                           RawCondition.get(), Equal.get());
    if (RawCondition.isInvalid())
      return true;
  }

  return buildMatchProjectionCondition(S, Projection, Loc, RawCondition.get())
      .isInvalid();
}

static bool buildAlternativeValuePatternCondition(
    Sema &S, SourceLocation Loc, Expr *Subject,
    const AlternativeTraitsInfo &Traits, MatchPatternInfo &PatternInfo,
    Sema::MatchPatternCheckingContext *CheckingContext) {
  MatchProjection *Projection = createMatchProjection(
      S, CheckingContext, Subject,
      {ProjectionOperation::AdvertisedValue, Traits.Type});
  PatternInfo.Projection = Projection;
  if (initializeAlternativeStateProjection(S, Loc, Subject, Traits,
                                           PatternInfo.SelectedAlternatives,
                                           Projection, CheckingContext))
    return true;
  PatternInfo.Condition = Projection->getConditionExpr();
  return false;
}

static void appendProjectionPath(const MatchPattern *Pattern,
                                 SmallVectorImpl<unsigned> &Path,
                                 Sema::MatchPatternState &State) {
  if (Pattern->getMatchPatternClass() ==
      MatchPattern::AlternativePatternClass) {
    const MatchPatternInfo &Info =
        State.get(const_cast<MatchPattern *>(Pattern));
    for (unsigned Index : Info.SelectedAlternatives)
      Path.push_back(Index + 1);
  }
  for (const MatchPattern *Child : Pattern->children())
    appendProjectionPath(Child, Path, State);
}

static ImplicitConversionSequence
getDeclarationPatternConversion(Sema &S, Expr *Subject, QualType PatternType) {
  return S.TryCopyInitializationConversion(
      Subject, PatternType, /*SuppressUserConversions=*/false,
      /*InOverloadResolution=*/true,
      /*AllowObjCWritebackConversion=*/false);
}

static bool isDeclarationPatternApplicable(Sema &S, Expr *Subject,
                                           QualType PatternType) {
  ImplicitConversionSequence ICS =
      getDeclarationPatternConversion(S, Subject, PatternType);
  if (!ICS.isStandard())
    return false;

  QualType SubjectType = Subject->getType();
  QualType DeclaredType = PatternType.getNonReferenceType();

  const StandardConversionSequence &SCS = ICS.Standard;
  if (PatternType->isReferenceType())
    return S.CompareReferenceRelationship(Subject->getExprLoc(), DeclaredType,
                                          SubjectType) == Sema::Ref_Compatible;

  if (S.Context.hasSameUnqualifiedType(SubjectType, DeclaredType))
    return true;

  // A non-reference base declaration copies or moves the corresponding base
  // subobject. Access is checked in the context of the match.
  if (SCS.Second == ICK_Derived_To_Base)
    return true;

  // Permit qualification, function-pointer, object-pointer-to-void, and
  // derived-to-base pointer conversions. Requiring the subject itself to be a
  // pointer excludes decay and null pointer constants.
  if ((DeclaredType->isPointerType() || DeclaredType->isMemberPointerType()) &&
      (SubjectType->isPointerType() || SubjectType->isMemberPointerType()))
    return SCS.Second == ICK_Identity ||
           (DeclaredType->isPointerType() &&
            SCS.Second == ICK_Pointer_Conversion);

  return false;
}

static QualType
deduceApplicableDeclarationPatternType(Sema &S, VarDecl *Declaration,
                                       Expr *Subject) {
  Sema::SFINAETrap Trap(S, /*WithAccessChecking=*/true);
  QualType DeducedType = S.deduceVarTypeFromInitializer(
      Declaration, Declaration->getDeclName(), Declaration->getType(),
      Declaration->getTypeSourceInfo(), Declaration->getSourceRange(),
      /*DirectInit=*/false, Subject);
  if (DeducedType.isNull() || Trap.hasErrorOccurred() ||
      (!isa<DecompositionDecl>(Declaration) &&
       !isDeclarationPatternApplicable(S, Subject, DeducedType)))
    return QualType();
  return DeducedType;
}

static bool isDecompositionDeclarationPatternApplicable(
    Sema &S, DecompositionDecl *Declaration, Expr *Subject) {
  Sema::SFINAETrap Trap(S, /*WithAccessChecking=*/true);
  UnsignedOrNone ElementCount = S.GetDecompositionElementCount(
      Subject->getType().getNonReferenceType(), Declaration->getLocation());
  if (!ElementCount || Trap.hasErrorOccurred())
    return false;

  ArrayRef<BindingDecl *> Bindings = Declaration->bindings();
  bool HasPack = llvm::any_of(Bindings, [](BindingDecl *Binding) {
    return Binding->isParameterPack();
  });
  return HasPack ? *ElementCount >= Bindings.size() - 1
                 : *ElementCount == Bindings.size();
}

static MatchPattern *
getDecompositionSubpatternPack(DecompositionPattern *Pattern) {
  for (MatchPattern *Child : Pattern->children()) {
    if (isArityInferredDecompositionPack(Child))
      return Child;
  }
  return nullptr;
}

static ArrayRef<MatchPattern *>
getDecompositionPatterns(DecompositionPattern *Pattern,
                         const Sema::MatchPatternState &State) {
  if (const MatchPatternInfo *Info = State.find(Pattern);
      Info && Info->HasExpandedPatterns)
    return Info->ExpandedPatterns;
  return Pattern->patterns();
}

static DeclarationPattern *
createDeclarationSubpatternPackElement(Sema &S, DeclarationPattern *Pattern) {
  VarDecl *Source = Pattern->getDeclaration();
  QualType Type =
      Source->getTypeSourceInfo()->getType().getNonPackExpansionType();
  TypeSourceInfo *TInfo =
      S.Context.getTrivialTypeSourceInfo(Type, Source->getTypeSpecStartLoc());
  VarDecl *Declaration = VarDecl::Create(
      S.Context, S.CurContext, Source->getInnerLocStart(),
      Source->getLocation(), Source->getIdentifier(), Type, TInfo, SC_None);
  Declaration->setImplicit();
  if (Source->hasAttrs())
    Declaration->setAttrs(Source->getAttrs());
  return cast<DeclarationPattern>(
      S.ActOnDeclarationPattern(Declaration, Pattern->getSourceRange(),
                                Pattern->getPackSourceDeclaration())
          .get());
}

static TypePattern *createTypeSubpatternPackElement(Sema &S,
                                                    TypePattern *Pattern) {
  QualType Type = cast<PackExpansionType>(Pattern->getType())->getPattern();
  TypeSourceInfo *TInfo =
      S.Context.getTrivialTypeSourceInfo(Type, Pattern->getBeginLoc());
  return cast<TypePattern>(S.ActOnTypePattern(TInfo).get());
}

static MatchPatternCheckResult
checkDecompositionSubpattern(Sema &S, Expr *Subject, MatchPattern *Pattern,
                             Sema::MatchPatternState &State,
                             Sema::MatchPatternCheckingContext *CheckingContext,
                             bool InstantiateDeclarationPatterns) {
  if (auto *Declaration = dyn_cast<DeclarationPattern>(Pattern);
      Declaration && (InstantiateDeclarationPatterns ||
                      Declaration->getPackSourceDeclaration() !=
                          Declaration->getDeclaration()))
    return S.CheckCompleteMatchPatternImpl(Subject, Pattern, State,
                                           CheckingContext);
  return S.CheckCompleteMatchPattern(Subject, Pattern, State, CheckingContext);
}

static ArrayRef<MatchPattern *>
expandDecompositionSubpatternPack(Sema &S, DecompositionPattern *Pattern,
                                  MatchPattern *Pack, unsigned Arity,
                                  Sema::MatchPatternState &State) {
  MatchPattern *UnwrappedPack = Pack->IgnoreParens();
  unsigned FixedPatterns = Pattern->getNumPatterns() - 1;
  unsigned PackSize = Arity - FixedPatterns;
  SmallVector<MatchPattern *, 8> Expanded;
  Expanded.reserve(Arity);
  SmallVector<VarDecl *, 8> ExpandedDeclarations;
  ExpandedDeclarations.reserve(PackSize);
  for (MatchPattern *Child : Pattern->children()) {
    if (Child != Pack) {
      Expanded.push_back(Child);
      continue;
    }
    for (unsigned I = 0; I != PackSize; ++I) {
      MatchPattern *Element;
      if (auto *Declaration = dyn_cast<DeclarationPattern>(UnwrappedPack)) {
        Element = createDeclarationSubpatternPackElement(S, Declaration);
        ExpandedDeclarations.push_back(
            cast<DeclarationPattern>(Element)->getDeclaration());
      } else if (auto *Type = dyn_cast<TypePattern>(UnwrappedPack)) {
        Element = createTypeSubpatternPackElement(S, Type);
      } else {
        Element = S.ActOnWildcardPattern(Pack->getEndLoc()).get();
      }
      Expanded.push_back(Element);
    }
  }

  MatchPattern **Storage = S.Context.Allocate<MatchPattern *>(Expanded.size());
  llvm::copy(Expanded, Storage);
  MatchPatternInfo &Info = State.get(Pattern);
  Info.ExpandedPatterns = {Storage, Expanded.size()};
  Info.HasExpandedPatterns = true;

  if (S.CurrentInstantiationScope && isa<DeclarationPattern>(UnwrappedPack)) {
    VarDecl *Source =
        cast<DeclarationPattern>(UnwrappedPack)->getPackSourceDeclaration();
    S.CurrentInstantiationScope->MakeInstantiatedLocalArgPack(Source);
    for (VarDecl *Declaration : ExpandedDeclarations)
      S.CurrentInstantiationScope->InstantiatedLocalPackArg(Source,
                                                            Declaration);
  }
  return Info.ExpandedPatterns;
}

static bool isReusableDecompositionDeclaration(const VarDecl *Declaration) {
  const auto *Decomposition = dyn_cast<DecompositionDecl>(Declaration);
  return Decomposition && Declaration->getType()->isReferenceType() &&
         Declaration->getType().getNonReferenceType().getQualifiers().empty();
}

static bool hasTupleLikeDecomposition(Sema &S, QualType Type,
                                      SourceLocation Loc) {
  Sema::SFINAETrap Trap(S, /*WithAccessChecking=*/true);
  TemplateArgumentListInfo Args;
  Args.addArgument(getTrivialTypeTemplateArgument(
      S, Loc, Type.getNonReferenceType().getUnqualifiedType()));
  LookupResult Value(S, S.PP.getIdentifierInfo("value"), Loc,
                     Sema::LookupOrdinaryName);
  return !lookupStdTypeTraitMember(S, Value, Loc, "tuple_size", Args, 0) &&
         !Value.empty() && !Trap.hasErrorOccurred();
}

static bool satisfiesRangeConcept(Sema &S, NamespaceDecl *Ranges,
                                  StringRef Name, QualType Type,
                                  SourceLocation Loc) {
  Sema::SFINAETrap Trap(S, /*WithAccessChecking=*/true);
  LookupResult Result(S, S.PP.getIdentifierInfo(Name), Loc,
                      Sema::LookupOrdinaryName);
  if (!S.LookupQualifiedName(Result, Ranges))
    return false;
  auto *Concept = Result.getAsSingle<ConceptDecl>();
  if (!Concept)
    return false;
  TemplateArgumentListInfo Args;
  Args.addArgument(getTrivialTypeTemplateArgument(
      S, Loc, S.Context.getLValueReferenceType(Type.getNonReferenceType())));
  ExprResult Constraint = S.CheckConceptTemplateId(
      CXXScopeSpec(), {}, DeclarationNameInfo(Concept->getDeclName(), Loc),
      Concept, Concept, &Args);
  return Constraint.isUsable() && !Trap.hasErrorOccurred() &&
         cast<ConceptSpecializationExpr>(Constraint.get())->isSatisfied();
}

static NamespaceDecl *lookupRangeDecompositionProtocol(Sema &S, QualType Type,
                                                       SourceLocation Loc) {
  Type = Type.getNonReferenceType();
  if (!Type->isRecordType() || hasTupleLikeDecomposition(S, Type, Loc))
    return nullptr;
  NamespaceDecl *Std = S.getStdNamespace();
  if (!Std)
    return nullptr;
  Sema::SFINAETrap Trap(S, /*WithAccessChecking=*/true);
  LookupResult Ranges(S, S.PP.getIdentifierInfo("ranges"), Loc,
                      Sema::LookupOrdinaryName);
  if (!S.LookupQualifiedName(Ranges, Std))
    return nullptr;
  auto *Namespace = Ranges.getAsSingle<NamespaceDecl>();
  if (!Namespace)
    return nullptr;

  for (StringRef Name : {"random_access_range", "sized_range"})
    if (!satisfiesRangeConcept(S, Namespace, Name, Type, Loc))
      return nullptr;
  return Namespace;
}

static ExprResult buildRangeDecompositionCall(Sema &S, NamespaceDecl *Ranges,
                                              StringRef Name, Expr *Subject,
                                              SourceLocation Loc) {
  LookupResult Result(S, S.PP.getIdentifierInfo(Name), Loc,
                      Sema::LookupOrdinaryName);
  if (!S.LookupQualifiedName(Result, Ranges))
    return ExprError();
  ExprResult Callee = S.BuildDeclarationNameExpr(CXXScopeSpec(), Result, false);
  if (Callee.isInvalid())
    return ExprError();
  return S.BuildCallExpr(nullptr, Callee.get(), Loc, Subject, Loc);
}

static Expr *rangeIndexLiteral(Sema &S, SourceLocation Loc, unsigned Index) {
  QualType Type = S.Context.getSizeType();
  return IntegerLiteral::Create(
      S.Context, llvm::APInt(S.Context.getIntWidth(Type), Index), Type, Loc);
}

static QualType lookupRangeDifferenceType(Sema &S, NamespaceDecl *Ranges,
                                          QualType Type, SourceLocation Loc) {
  LookupResult Result(S, S.PP.getIdentifierInfo("range_difference_t"), Loc,
                      Sema::LookupOrdinaryName);
  if (!S.LookupQualifiedName(Result, Ranges))
    return {};
  auto *Alias = Result.getAsSingle<TypeAliasTemplateDecl>();
  if (!Alias)
    return {};
  TemplateArgumentListInfo Args;
  Args.addArgument(getTrivialTypeTemplateArgument(
      S, Loc, S.Context.getLValueReferenceType(Type.getNonReferenceType())));
  return S.CheckTemplateIdType(ElaboratedTypeKeyword::None, TemplateName(Alias),
                               Loc, Args, nullptr, false);
}

static MatchPatternCheckResult checkRangeDecompositionPattern(
    Sema &S, NamespaceDecl *Ranges, Expr *Subject,
    DecompositionPattern *Pattern, MatchPattern *Pack,
    Sema::MatchPatternState &State,
    Sema::MatchPatternCheckingContext *CheckingContext) {
  SourceLocation Loc = Pattern->getBeginLoc();
  if (Pack && !isa<WildcardPattern>(Pack->IgnoreParens())) {
    S.Diag(Pack->getBeginLoc(),
           diag::err_decomp_pattern_range_declaration_pack);
    return MatchPatternCheckResult::Error;
  }
  MatchProjection *Projection = findMatchProjection(
      CheckingContext, Subject, {ProjectionOperation::RangeDecomposition});
  if (!Projection) {
    Projection = createMatchProjection(
        S, CheckingContext, Subject, {ProjectionOperation::RangeDecomposition});
    Projection->setContiguousRange(satisfiesRangeConcept(
        S, Ranges, "contiguous_range", Subject->getType(), Loc));
    VarDecl *Holding =
        BuildVarDecl(S, Loc, S.Context.getAutoRRefDeductType(), Subject);
    if (Holding->isInvalidDecl())
      return MatchPatternCheckResult::Error;
    Projection->setHoldingVar(Holding);
    Expr *HoldingRef = S.BuildDeclRefExpr(
        Holding, Holding->getType().getNonReferenceType(), VK_LValue, Loc);
    ExprResult Size =
        buildRangeDecompositionCall(S, Ranges, "size", HoldingRef, Loc);
    if (Size.isInvalid())
      return MatchPatternCheckResult::Error;
    VarDecl *SizeVar =
        BuildVarDecl(S, Loc, S.Context.getAutoDeductType(), Size.get());
    if (SizeVar->isInvalidDecl())
      return MatchPatternCheckResult::Error;
    Projection->setIntermediateVar(SizeVar);
    Projection->setIntermediateExpr(
        S.BuildDeclRefExpr(SizeVar, SizeVar->getType(), VK_LValue, Loc));
    ExprResult Begin =
        buildRangeDecompositionCall(S, Ranges, "begin", HoldingRef, Loc);
    if (Begin.isInvalid() ||
        buildMatchProjectionValue(S, Projection, Loc, Begin.get(), VK_LValue,
                                  MatchProjection::ValueSource::Intermediate,
                                  S.Context.getAutoDeductType())
            .isInvalid())
      return MatchPatternCheckResult::Error;
  }
  State.get(Pattern).Projection = Projection;
  unsigned FixedPatterns = Pattern->getNumPatterns() - (Pack != nullptr);
  if (Pack && FixedPatterns == 0) {
    State.get(Pattern).Condition =
        new (S.Context) CXXBoolLiteralExpr(true, S.Context.BoolTy, Loc);
  } else {
    ExprResult Condition =
        S.BuildBinOp(S.getCurScope(), Loc, Pack ? BO_GE : BO_EQ,
                     Projection->getIntermediateExpr(),
                     rangeIndexLiteral(S, Loc, FixedPatterns));
    if (Condition.isInvalid())
      return MatchPatternCheckResult::Error;
    State.get(Pattern).Condition = Condition.get();
    if (!Pack)
      if (auto *Comparison = dyn_cast<BinaryOperator>(Condition.get())) {
        auto *Test = new (S.Context) MatchIntegralPatternTest{
            Comparison,
            llvm::APSInt(
                llvm::APInt(
                    S.Context.getIntWidth(Comparison->getLHS()->getType()),
                    FixedPatterns),
                Comparison->getLHS()->getType()->isUnsignedIntegerType())};
        S.Context.addDestruction(Test);
        State.get(Pattern).IntegralTest = Test;
      }
  }

  QualType DifferenceType =
      lookupRangeDifferenceType(S, Ranges, Subject->getType(), Loc);
  if (DifferenceType.isNull())
    return MatchPatternCheckResult::Error;
  SmallVector<MatchProjection *, 8> Elements;
  bool FromEnd = false;
  for (auto [I, Child] : llvm::enumerate(Pattern->patterns())) {
    if (Child == Pack) {
      FromEnd = true;
      Elements.push_back(nullptr);
      continue;
    }
    unsigned Index = FromEnd ? Pattern->getNumPatterns() - I : I;
    ProjectionKey Key{FromEnd ? ProjectionOperation::RangeSuffixElement
                              : ProjectionOperation::RangeElement,
                      {},
                      Index};
    MatchProjection *Element =
        findMatchProjection(CheckingContext, Subject, Key);
    if (!Element) {
      Element = createMatchProjection(S, CheckingContext, Subject, Key);
      ExprResult Offset = rangeIndexLiteral(S, Loc, Index);
      if (FromEnd)
        Offset = S.BuildBinOp(S.getCurScope(), Loc, BO_Sub,
                              Projection->getIntermediateExpr(), Offset.get());
      if (Offset.isInvalid())
        return MatchPatternCheckResult::Error;
      Offset = S.BuildCXXNamedCast(
          Loc, tok::kw_static_cast,
          S.Context.getTrivialTypeSourceInfo(DifferenceType, Loc), Offset.get(),
          SourceRange(Loc), SourceRange(Loc));
      if (Offset.isInvalid())
        return MatchPatternCheckResult::Error;
      ExprResult Position =
          S.BuildBinOp(S.getCurScope(), Loc, BO_Add,
                       Projection->getProjectedExpr(), Offset.get());
      if (Position.isInvalid())
        return MatchPatternCheckResult::Error;
      ExprResult Value =
          S.BuildUnaryOp(S.getCurScope(), Loc, UO_Deref, Position.get());
      if (Value.isInvalid() ||
          buildMatchProjectionValue(S, Element, Loc, Value.get(),
                                    Value.get()->isLValue() ? VK_LValue
                                                            : VK_XValue)
              .isInvalid())
        return MatchPatternCheckResult::Error;
    }
    Elements.push_back(Element);
    auto Result = checkDecompositionSubpattern(
        S, Element->getProjectedExpr(), Child, State, CheckingContext,
        /*InstantiateDeclarationPatterns=*/false);
    if (Result != MatchPatternCheckResult::Checked)
      return Result;
    if (CheckingContext)
      appendProjectionPath(Child, CheckingContext->CurrentProjectionPath,
                           State);
  }
  State.get(Pattern).RangeElements = ArrayRef(Elements).copy(S.Context);
  return MatchPatternCheckResult::Checked;
}

enum class CastProjectionResult { NotApplicable, Success, Error };

static bool isDynamicCastDeclaration(Sema &S, SourceLocation Loc,
                                     QualType SubjectType,
                                     QualType PatternType) {
  if (!SubjectType->isRecordType() || !PatternType->isRecordType())
    return false;

  QualType SourceClass = SubjectType.getUnqualifiedType();
  QualType TargetClass = PatternType.getUnqualifiedType();
  CXXRecordDecl *SourceRecord = SourceClass->getAsCXXRecordDecl();
  CXXRecordDecl *TargetRecord = TargetClass->getAsCXXRecordDecl();
  SourceRecord = SourceRecord ? SourceRecord->getDefinition() : nullptr;
  TargetRecord = TargetRecord ? TargetRecord->getDefinition() : nullptr;
  return SourceRecord && TargetRecord && SourceRecord->isPolymorphic() &&
         S.IsDerivedFrom(Loc, TargetClass, SourceClass);
}

static QualType
getDirectConcreteDeclarationType(const AlternativePattern *Pattern) {
  const MatchPattern *SubPattern = Pattern->getSubPattern();
  if (!SubPattern)
    return {};
  SubPattern = SubPattern->IgnoreParens();

  QualType Type;
  if (const auto *Declaration = dyn_cast<DeclarationPattern>(SubPattern)) {
    const VarDecl *Variable = Declaration->getDeclaration();
    if (isa<DecompositionDecl>(Variable))
      return {};
    Type = Variable->getType();
  } else if (const auto *Typed = dyn_cast<TypePattern>(SubPattern)) {
    Type = Typed->getType();
  } else {
    return {};
  }

  if (Type.isNull() || Type->getContainedAutoType() || Type->isDependentType())
    return {};
  return Type;
}

static bool canDeclarationMatchProjection(Sema &S, SourceLocation Loc,
                                          QualType PatternType,
                                          Expr *Projection) {
  QualType ProjectionType = Projection->getType();
  if (PatternType->isVoidType() || ProjectionType->isVoidType())
    return PatternType->isVoidType() && ProjectionType->isVoidType();

  if (isDeclarationPatternApplicable(S, Projection, PatternType))
    return true;

  QualType TargetType =
      PatternType.getNonReferenceType().getUnqualifiedType();
  return isDynamicCastDeclaration(S, Loc, ProjectionType, TargetType);
}

static Expr *getDecompositionElement(Sema &S, Expr *Subject,
                                     BindingDecl *Binding) {
  ExprValueKind ValueKind = Subject->isLValue() ? VK_LValue : VK_XValue;
  // Accessing a genuine reference member is always an lvalue, including
  // through an xvalue object. Synthetic product fields instead encode the
  // original category of each match subject and are handled below.
  if (const auto *Member =
          dyn_cast<MemberExpr>(Binding->getBinding()->IgnoreParenImpCasts()))
    if (const auto *Field = dyn_cast<FieldDecl>(Member->getMemberDecl());
        Field && Field->getType()->isReferenceType())
      ValueKind = Binding->getBinding()->getValueKind();
  if (S.isMatchSubjectProductType(Subject->getType())) {
    const auto *Member =
        dyn_cast<MemberExpr>(Binding->getBinding()->IgnoreParenImpCasts());
    const auto *Field =
        Member ? dyn_cast<FieldDecl>(Member->getMemberDecl()) : nullptr;
    assert(Field && "in-place match product must decompose into fields");
    if (Field->getType()->isLValueReferenceType())
      ValueKind = VK_LValue;
    else
      ValueKind = VK_XValue;
  }
  if (VarDecl *HoldingVar = Binding->getHoldingVar())
    ValueKind = HoldingVar->getType()->isLValueReferenceType() ? VK_LValue
                                                               : VK_XValue;
  return asValueKind(S, Binding->getBinding(), ValueKind);
}

static void setCastProjection(Sema::MatchPatternState &State,
                              MatchPattern *Pattern,
                              MatchProjection *Projection) {
  State.get(Pattern).Projection = Projection;
}

static CastProjectionResult buildDeclarationLikeCastProjection(
    Sema &S, Expr *Subject, MatchPattern *Pattern, QualType PatternType,
    Sema::MatchPatternState &State,
    Sema::MatchPatternCheckingContext *CheckingContext) {
  SourceLocation Loc = Pattern->getBeginLoc();
  QualType TargetType = PatternType.getNonReferenceType().getUnqualifiedType();
  ProjectionKey Key{ProjectionOperation::DynamicCast, TargetType};
  if (MatchProjection *Projection =
          findMatchProjection(CheckingContext, Subject, Key)) {
    setCastProjection(State, Pattern, Projection);
    return CastProjectionResult::Success;
  }

  ExprValueKind SubjectValueKind = Subject->getValueKind();
  QualType Deduced = S.Context.getAutoRRefDeductType();
  VarDecl *HoldingVar = BuildVarDecl(S, Loc, Deduced, Subject);
  if (HoldingVar->isInvalidDecl())
    return CastProjectionResult::Error;
  QualType SubjectType = HoldingVar->getType().getNonReferenceType();
  Expr *HoldingRef =
      S.BuildDeclRefExpr(HoldingVar, SubjectType, VK_LValue, Loc);
  if (!isDynamicCastDeclaration(S, Loc, SubjectType, TargetType))
    return CastProjectionResult::NotApplicable;

  QualType DynamicTargetType =
      TargetType.withCVRQualifiers(SubjectType.getCVRQualifiers());
  DynamicTargetType = S.Context.getPointerType(DynamicTargetType);
  ExprResult AddrOf =
      S.ActOnUnaryOp(S.getCurScope(), Loc, tok::TokenKind::amp, HoldingRef);
  if (AddrOf.isInvalid())
    return CastProjectionResult::Error;

  TypeSourceInfo *TSI =
      S.Context.getTrivialTypeSourceInfo(DynamicTargetType, Loc);
  ExprResult CastExpr =
      S.BuildCXXNamedCast({}, tok::kw_dynamic_cast, TSI, AddrOf.get(), {}, {});
  if (CastExpr.isInvalid())
    return CastProjectionResult::Error;

  MatchProjection *Projection =
      createMatchProjection(S, CheckingContext, Subject, Key);
  setCastProjection(State, Pattern, Projection);
  Projection->setHoldingVar(HoldingVar);

  VarDecl *CastVar =
      BuildVarDecl(S, Loc, S.Context.getAutoDeductType(), CastExpr.get());
  if (CastVar->isInvalidDecl())
    return CastProjectionResult::Error;
  Projection->setIntermediateVar(CastVar);
  Expr *CastRef = S.BuildDeclRefExpr(
      CastVar, CastVar->getType().getNonReferenceType(), VK_LValue, Loc);

  ExprResult RawCondition = S.CheckBooleanCondition(Loc, CastRef);
  if (RawCondition.isInvalid())
    return CastProjectionResult::Error;
  ExprResult Condition =
      buildMatchProjectionCondition(S, Projection, Loc, RawCondition.get());
  if (Condition.isInvalid())
    return CastProjectionResult::Error;

  if (TargetType->isVoidType())
    return CastProjectionResult::Success;

  ExprResult Projected =
      S.ActOnUnaryOp(S.getCurScope(), Loc, tok::TokenKind::star, CastRef);
  if (Projected.isInvalid())
    return CastProjectionResult::Error;
  ExprValueKind ProjectedValueKind = SubjectValueKind;
  Expr *ProjectedExpr =
      asValueKind(S, Projected.get(), ProjectedValueKind);
  return buildMatchProjectionValue(S, Projection, Loc, ProjectedExpr,
                                   ProjectedValueKind,
                                   MatchProjection::ValueSource::Intermediate)
                 .isInvalid()
             ? CastProjectionResult::Error
             : CastProjectionResult::Success;
}

static MatchPatternCheckResult checkClosedAlternativeSubPattern(
    Sema &S, Expr *Subject, AlternativePattern *Pattern,
    Sema::MatchPatternState &State,
    Sema::MatchPatternCheckingContext *CheckingContext) {
  if (TypePattern *Selector = Pattern->getTypeSelector())
    State.get(Selector).TypePatternResolved = true;

  return S.CheckCompleteMatchPattern(Subject, Pattern->getSubPattern(), State,
                                     CheckingContext);
}

static MatchPatternCheckResult checkOpenAlternativePattern(
    Sema &S, Expr *Subject, AlternativePattern *Pattern,
    const AlternativeTraitsInfo &Traits, Sema::MatchPatternState &State,
    Sema::MatchPatternCheckingContext *CheckingContext) {
  SourceLocation Loc = Pattern->getBeginLoc();
  QualType SubjectType = Subject->getType().getNonReferenceType();
  if (Pattern->isNamed() || Pattern->isParameterizedNamed()) {
    S.Diag(Pattern->getDiscriminatorRange().getBegin(),
           diag::err_alternative_name_not_found)
        << Pattern->getName() << SubjectType;
    return MatchPatternCheckResult::Error;
  }
  if (Pattern->isTypeConstraintSelected()) {
    S.Diag(Pattern->getDiscriminatorRange().getBegin(),
           diag::err_open_alternative_type_constraint_selector)
        << SubjectType;
    return MatchPatternCheckResult::Error;
  }

  MatchPatternInfo &PatternInfo = State.get(Pattern);
  PatternInfo.IsOpenAlternative = true;

  ExprValueKind SubjectValueKind = Subject->getValueKind();

  if (Pattern->isEmpty()) {
    if (!Traits.OpenHasValue) {
      S.Diag(Loc, diag::err_empty_alternative_not_found) << SubjectType;
      return MatchPatternCheckResult::Error;
    }

    ProjectionKey Key{ProjectionOperation::OpenEmpty, Traits.Type};
    if (MatchProjection *Projection =
            findMatchProjection(CheckingContext, Subject, Key)) {
      PatternInfo.Projection = Projection;
      return MatchPatternCheckResult::Checked;
    }

    MatchProjection *Projection =
        createMatchProjection(S, CheckingContext, Subject, Key);
    PatternInfo.Projection = Projection;
    ExprResult ForwardedRef = buildAlternativeHoldingRef(
        S, Loc, Subject, Projection, CheckingContext, SubjectValueKind);
    if (ForwardedRef.isInvalid())
      return MatchPatternCheckResult::Error;
    ExprResult HasValueCall = buildAlternativeTraitsCall(
        S, Loc, Traits, "has_value", ForwardedRef.get());
    if (HasValueCall.isInvalid())
      return MatchPatternCheckResult::Error;
    VarDecl *HasValueVar = BuildVarDecl(
        S, Loc, S.Context.getAutoDeductType(), HasValueCall.get());
    if (HasValueVar->isInvalidDecl())
      return MatchPatternCheckResult::Error;
    Projection->setIntermediateVar(HasValueVar);
    Expr *HasValueRef =
        S.BuildDeclRefExpr(HasValueVar,
                           HasValueVar->getType().getNonReferenceType(),
                           VK_LValue, Loc);
    ExprResult HasValueCondition =
        S.CheckBooleanCondition(Loc, HasValueRef);
    if (HasValueCondition.isInvalid())
      return MatchPatternCheckResult::Error;
    ExprResult RawCondition =
        S.CreateBuiltinUnaryOp(Loc, UO_LNot, HasValueCondition.get());
    if (RawCondition.isInvalid())
      return MatchPatternCheckResult::Error;
    return buildMatchProjectionCondition(S, Projection, Loc, RawCondition.get())
                   .isInvalid()
               ? MatchPatternCheckResult::Error
               : MatchPatternCheckResult::Checked;
  }

  DeclarationPattern *InitializationPattern = nullptr;
  TypePattern *InitializationTypePattern = nullptr;
  if (!Pattern->isSelected() && Pattern->getSubPattern())
    if (MatchPattern *SubPattern = Pattern->getSubPattern()->IgnoreParens()) {
      InitializationPattern = dyn_cast<DeclarationPattern>(SubPattern);
      InitializationTypePattern = dyn_cast<TypePattern>(SubPattern);
    }

  if (!Pattern->isTypeSelected() && !InitializationPattern &&
      !InitializationTypePattern) {
    S.Diag(Loc, diag::err_open_alternative_pattern_not_type_directed)
        << SubjectType;
    return MatchPatternCheckResult::Error;
  }
  bool IsInitialization =
      InitializationPattern != nullptr || InitializationTypePattern != nullptr;
  QualType RequestedType =
      InitializationPattern ? InitializationPattern->getDeclaration()->getType()
      : InitializationTypePattern ? InitializationTypePattern->getType()
                                  : Pattern->getTypeSelector()->getType();
  if (RequestedType->getContainedAutoType() || RequestedType->isVoidType()) {
    S.Diag(Loc, diag::err_open_alternative_pattern_not_type_directed)
        << SubjectType;
    return MatchPatternCheckResult::Error;
  }

  PatternInfo.IsOpenAlternativeInitialization = IsInitialization;
  PatternInfo.OpenAlternativeType = RequestedType;

  auto CheckSubPattern = [&](Expr *ProjectedSubject) {
    if (shouldDeferAlternativeProjection(Pattern, CheckingContext))
      ProjectedSubject = nullptr;
    return S.CheckCompleteMatchPattern(
        ProjectedSubject, Pattern->getSubPattern(), State, CheckingContext);
  };

  ProjectionKey Key{IsInitialization ? ProjectionOperation::OpenInit
                                     : ProjectionOperation::OpenCast,
                    RequestedType};
  if (MatchProjection *Projection =
          findMatchProjection(CheckingContext, Subject, Key)) {
    PatternInfo.Projection = Projection;
    return CheckSubPattern(Projection->getProjectedExpr());
  }

  MatchProjection *Projection =
      createMatchProjection(S, CheckingContext, Subject, Key);
  PatternInfo.Projection = Projection;
  ExprResult ForwardedRef = buildAlternativeHoldingRef(
      S, Loc, Subject, Projection, CheckingContext, SubjectValueKind);
  if (ForwardedRef.isInvalid())
    return MatchPatternCheckResult::Error;

  StringRef Operation = IsInitialization ? "try_init" : "try_cast";
  ExprResult OperationCall =
      buildOpenAlternativeTraitsCall(S, Loc, Traits, SubjectType, Operation,
                                     RequestedType, ForwardedRef.get());
  if (OperationCall.isInvalid())
    return MatchPatternCheckResult::Error;

  ExprValueKind OperationValueKind = OperationCall.get()->getValueKind();
  QualType CastVarType = OperationValueKind == VK_PRValue
                             ? S.Context.getAutoDeductType()
                             : S.Context.getAutoRRefDeductType();
  VarDecl *CastVar = BuildVarDecl(S, Loc, CastVarType, OperationCall.get());
  if (CastVar->isInvalidDecl())
    return MatchPatternCheckResult::Error;
  Projection->setIntermediateVar(CastVar);

  auto BuildCastRef = [&]() {
    return S.BuildDeclRefExpr(CastVar, CastVar->getType().getNonReferenceType(),
                              VK_LValue, Loc);
  };
  auto BuildForwardedCastRef = [&]() {
    ExprValueKind StoredValueKind =
        OperationValueKind == VK_LValue ? VK_LValue : VK_XValue;
    return asValueKind(S, BuildCastRef(), StoredValueKind);
  };
  auto BuildProjection = [&]() {
    ExprResult CastRef = S.DefaultLvalueConversion(BuildForwardedCastRef());
    if (CastRef.isInvalid())
      return ExprError();
    return S.ActOnUnaryOp(S.getCurScope(), Loc, tok::TokenKind::star,
                          CastRef.get());
  };
  bool InvalidOperationResult = false;
  {
    Sema::SFINAETrap Trap(S, /*ForValidityCheck=*/true);
    ExprResult ConditionProbe = S.CheckBooleanCondition(Loc, BuildCastRef());
    ExprResult ProjectionProbe = BuildProjection();
    InvalidOperationResult = ConditionProbe.isInvalid() ||
                             ProjectionProbe.isInvalid() ||
                             Trap.hasErrorOccurred();
  }
  if (InvalidOperationResult) {
    S.Diag(Loc, diag::err_open_alternative_operation_result)
        << SubjectType << Operation;
    return MatchPatternCheckResult::Error;
  }

  ExprResult RawCondition = S.CheckBooleanCondition(Loc, BuildCastRef());
  assert(RawCondition.isUsable() &&
         "validated open protocol result became invalid");
  if (buildMatchProjectionCondition(S, Projection, Loc, RawCondition.get())
          .isInvalid())
    return MatchPatternCheckResult::Error;

  ExprResult Projected = BuildProjection();
  assert(Projected.isUsable() &&
         "validated open protocol dereference became invalid");
  // An open protocol controls the projection category through operator* on its
  // operation result. A projected prvalue is materialized for the nested
  // pattern.
  ExprValueKind ProjectedValueKind = Projected.get()->getValueKind();
  if (ProjectedValueKind == VK_PRValue)
    ProjectedValueKind = VK_XValue;
  ExprResult ProjectedRef = buildMatchProjectionValue(
      S, Projection, Loc, Projected.get(), ProjectedValueKind,
      MatchProjection::ValueSource::Intermediate);
  if (ProjectedRef.isInvalid())
    return MatchPatternCheckResult::Error;
  return CheckSubPattern(ProjectedRef.get());
}

class MatchCandidatePlanner {
  Sema &S;
  AlternativePattern *Candidate;
  const AlternativeTraitsInfo &Traits;
  Sema::MatchPatternState &State;
  Sema::MatchPatternCheckingContext &CheckingContext;

  bool canMatchDeclaration(DeclarationPattern *Pattern, Expr *Subject) {
    VarDecl *VD = Pattern->getDeclaration();
    if (auto *Decomposition = dyn_cast<DecompositionDecl>(VD))
      return isDecompositionDeclarationPatternApplicable(S, Decomposition,
                                                         Subject);

    if (VD->getType()->getContainedAutoType())
      return !deduceApplicableDeclarationPatternType(S, VD, Subject).isNull();

    return canDeclarationMatchProjection(S, Pattern->getBeginLoc(),
                                         VD->getType(), Subject);
  }

  bool canMatchDecomposition(DecompositionPattern *Pattern, Expr *Subject) {
    if (lookupRangeDecompositionProtocol(S, Subject->getType(),
                                         Pattern->getBeginLoc()))
      return true;
    Sema::SFINAETrap Trap(S, /*WithAccessChecking=*/true);
    UnsignedOrNone ElementCount = S.GetDecompositionElementCount(
        Subject->getType().getNonReferenceType(), Pattern->getBeginLoc());
    if (!ElementCount || Trap.hasErrorOccurred())
      return true;

    if (getDecompositionSubpatternPack(Pattern))
      return *ElementCount >= Pattern->getNumPatterns() - 1;
    return *ElementCount == Pattern->getNumPatterns();
  }

  bool canMatch(MatchPattern *Pattern, Expr *Subject) {
    switch (Pattern->getMatchPatternClass()) {
    case MatchPattern::WildcardPatternClass:
      return true;

    case MatchPattern::ParenPatternClass:
      return canMatch(cast<ParenPattern>(Pattern)->getSubPattern(), Subject);

    case MatchPattern::DeclarationPatternClass:
      return canMatchDeclaration(cast<DeclarationPattern>(Pattern), Subject);

    case MatchPattern::RangePatternClass:
      return Subject->getType()->isIntegralOrEnumerationType();

    case MatchPattern::DecompositionPatternClass:
      return canMatchDecomposition(cast<DecompositionPattern>(Pattern),
                                   Subject);

    case MatchPattern::AndPatternClass:
      for (MatchPattern *Conjunct : cast<AndPattern>(Pattern)->conjuncts()) {
        if (!canMatch(Conjunct, Subject))
          return false;
      }
      return true;

    case MatchPattern::OrPatternClass:
      for (MatchPattern *Alternative :
           cast<OrPattern>(Pattern)->alternatives()) {
        if (canMatch(Alternative, Subject))
          return true;
      }
      return false;

    default:
      return true;
    }
  }

  bool isCovered(unsigned Index) {
    return S.ClassifyMatchCandidateDomain(
               *CheckingContext.CandidateUsefulness.Context,
               {CheckingContext.CandidateUsefulness.RootPattern, Candidate,
                State, Traits.Projections, Index}) ==
           Sema::MatchPatternUsefulness::NotUseful;
  }

public:
  MatchCandidatePlanner(Sema &S, AlternativePattern *Candidate,
                        const AlternativeTraitsInfo &Traits,
                        Sema::MatchPatternState &State,
                        Sema::MatchPatternCheckingContext &CheckingContext)
      : S(S), Candidate(Candidate), Traits(Traits), State(State),
        CheckingContext(CheckingContext) {}

  void preselect(SmallVectorImpl<unsigned> &Selected) {
    if (!CheckingContext.isCheckingCandidate() ||
        !CheckingContext.PlannedAlternativeSelections.empty() ||
        !CheckingContext.CandidateUsefulness.Context ||
        !CheckingContext.CandidateUsefulness.RootPattern ||
        !Candidate->getSubPattern())
      return;

    SmallVector<unsigned, 4> Retained;
    bool NeedsApplicabilityCheck =
        getDirectConcreteDeclarationType(Candidate).isNull();
    for (unsigned Index : Selected) {
      if (isCovered(Index))
        continue;

      if (!NeedsApplicabilityCheck) {
        Retained.push_back(Index);
        continue;
      }
      OpaqueValueExpr Projected(
          Candidate->getBeginLoc(), Traits.Projections->Types[Index],
          Traits.Projections->ValueKinds[Index], OK_Ordinary);
      if (canMatch(Candidate->getSubPattern(), &Projected))
        Retained.push_back(Index);
    }

    // Preserve candidate-based diagnostics when no state is viable.
    if (!Retained.empty())
      Selected = std::move(Retained);
  }
};

static MatchPatternCheckResult checkBracedAlternativePattern(
    Sema &S, Expr *Subject, AlternativePattern *Pattern,
    Sema::MatchPatternState &State,
    Sema::MatchPatternCheckingContext *CheckingContext) {
  SourceLocation Loc = Pattern->getBeginLoc();
  QualType SubjectType = Subject->getType().getNonReferenceType();
  if ((Pattern->getSelector() || Pattern->isTypeConstraintSelected()) &&
      static_cast<bool>(Pattern->getDependence() &
                        ExprDependence::Instantiation)) {
    MatchPattern *Selector = Pattern->getSelector();
    if (Pattern->isTypeSelected()) {
      auto Result = S.CheckCompleteMatchPattern(nullptr, Selector, State,
                                                CheckingContext);
      if (Result != MatchPatternCheckResult::Checked)
        return Result;
    }
    if (!Pattern->getSubPattern())
      return MatchPatternCheckResult::Checked;
    return S.CheckCompleteMatchPattern(nullptr, Pattern->getSubPattern(), State,
                                       CheckingContext);
  }
  AlternativeTraitsInfo Traits;
  Sema::MatchProjectionCache *Cache =
      CheckingContext ? &CheckingContext->Projections : nullptr;
  if (lookupAlternativeTraits(S, Loc, SubjectType, Traits, Cache))
    return MatchPatternCheckResult::Error;
  if (Traits.IsOpen)
    return checkOpenAlternativePattern(S, Subject, Pattern, Traits, State,
                                       CheckingContext);

  if (determineAlternativeProjections(S, Loc, Subject, Traits, Cache))
    return MatchPatternCheckResult::Error;

  bool DeferProjection =
      shouldDeferAlternativeProjection(Pattern, CheckingContext);
  llvm::SmallVector<unsigned, 4> Selected;
  if (Pattern->isNamed()) {
    std::optional<unsigned> Named =
        lookupAlternativeName(S, Pattern->getDiscriminatorRange().getBegin(),
                              SubjectType, Traits, Pattern->getName());
    if (!Named)
      return MatchPatternCheckResult::Error;
    Selected.push_back(*Named);
  }

  if (Pattern->isParameterizedNamed()) {
    std::optional<unsigned> Named =
        lookupParameterizedAlternativeName(S, SubjectType, Traits, Pattern);
    if (!Named)
      return MatchPatternCheckResult::Error;
    Selected.push_back(*Named);
  }

  bool UsesAdvertisedTypes =
      Pattern->isTypeSelected() || Pattern->isTypeConstraintSelected();
  QualType DirectDeclarationType =
      UsesAdvertisedTypes ? QualType()
                          : getDirectConcreteDeclarationType(Pattern);

  if (Pattern->isEmpty()) {
    for (unsigned I = 0; I < Traits.Domain->States.size(); ++I)
      if (Traits.Domain->States[I].IsEmpty)
        Selected.push_back(I);
    if (Selected.empty()) {
      S.Diag(Loc, diag::err_empty_alternative_not_found) << SubjectType;
      return MatchPatternCheckResult::Error;
    }
  } else if (!Pattern->isNamed() && !Pattern->isParameterizedNamed()) {
    for (unsigned I = 0; I < Traits.Domain->States.size(); ++I) {
      if (!Traits.Domain->States[I].isProjectable())
        continue;
      if (!DirectDeclarationType.isNull()) {
        OpaqueValueExpr Projection(Loc, Traits.Projections->Types[I],
                                   Traits.Projections->ValueKinds[I],
                                   OK_Ordinary);
        if (!canDeclarationMatchProjection(S, Loc, DirectDeclarationType,
                                           &Projection))
          continue;
      }
      // A type selector names the advertised alternative; it does not test
      // whether the projection could initialize an object of that type.
      if (Pattern->isTypeSelected() &&
          !S.Context.hasSameType(Pattern->getTypeSelector()->getType(),
                                 Traits.Domain->States[I].Type))
        continue;
      Selected.push_back(I);
    }

    // Cheap planning precedes candidate declarations and their initializers.
    // Covered domains are omitted without instantiating their constraints.
    if (!UsesAdvertisedTypes && CheckingContext)
      MatchCandidatePlanner(S, Pattern, Traits, State, *CheckingContext)
          .preselect(Selected);

    if (Selected.empty()) {
      S.Diag(Loc, diag::err_match_pattern_no_viable_candidate)
          << /*BracedAlternative=*/true << SubjectType;
      return MatchPatternCheckResult::Error;
    }

    assert(CheckingContext &&
           "generic alternative patterns require a projection cache");
    if (!CheckingContext)
      return MatchPatternCheckResult::Error;

    if (CheckingContext->isDeferring() &&
        (Selected.size() > 1 || DeferProjection)) {
      CheckingContext->AlternativeChoices.push_back(
          {Selected, Selected.front()});
      return checkClosedAlternativeSubPattern(S, nullptr, Pattern, State,
                                              CheckingContext);
    }
    if (!CheckingContext->isDeferring()) {
      std::optional<unsigned> Chosen =
          CheckingContext->selectAlternative(Selected);
      if (!Chosen)
        return MatchPatternCheckResult::Error;
      Selected.assign(1, *Chosen);
    }
  }

  if (Selected.size() == 1 && CheckingContext &&
      CheckingContext->CandidateUsefulness.Context &&
      CheckingContext->CandidateUsefulness.RootPattern) {
    Sema::MatchCandidateDomain Domain{
        CheckingContext->CandidateUsefulness.RootPattern, Pattern, State,
        Traits.Projections, Selected.front()};
    auto &Usefulness = *CheckingContext->CandidateUsefulness.Context;
    if (S.ClassifyMatchCandidateDomain(Usefulness, Domain) ==
        Sema::MatchPatternUsefulness::NotUseful) {
      S.RecordCoveredMatchCandidateDomain(
          Usefulness, Domain, CheckingContext->CandidateUsefulness.CaseIndex);
      return MatchPatternCheckResult::Covered;
    }
  }

  MatchPatternInfo &PatternInfo = State.get(Pattern);
  storeAlternativeTraitsInfo(S, PatternInfo, Traits, Selected);

  if (Pattern->getSubPattern() &&
      !Traits.Domain->States[Selected.front()].isProjectable()) {
    S.Diag(Loc, diag::err_alternative_state_not_projectable)
        << SubjectType << Selected.front();
    return MatchPatternCheckResult::Error;
  }

  auto CheckSubPattern = [&](Expr *ProjectedSubject) {
    size_t SavedProjectionPathSize =
        CheckingContext ? CheckingContext->CurrentProjectionPath.size() : 0;
    size_t SavedDiscriminatorPathSize =
        CheckingContext ? CheckingContext->CurrentDiscriminatorPath.size() : 0;
    llvm::scope_exit RestoreProjectionPath([&] {
      if (CheckingContext) {
        CheckingContext->CurrentProjectionPath.resize(SavedProjectionPathSize);
        CheckingContext->CurrentDiscriminatorPath.resize(
            SavedDiscriminatorPathSize);
      }
    });
    if (CheckingContext) {
      CheckingContext->CurrentProjectionPath.push_back(Selected.front() + 1);
      CheckingContext->CurrentDiscriminatorPath.push_back(Selected.front() + 1);
    }
    if (const ConceptReference *Constraint =
            Pattern->getTypeConstraintSelector()) {
      QualType DeclaredType = Traits.Domain->States[Selected.front()].Type;
      std::optional<bool> Satisfied =
          satisfiesTypeConstraint(S, Constraint, DeclaredType);
      if (!Satisfied)
        return MatchPatternCheckResult::Error;
      if (!*Satisfied) {
        S.Diag(Constraint->getLocation(),
               diag::err_type_constraint_selector_not_satisfied)
            << DeclaredType << Constraint->getNamedConcept();
        return MatchPatternCheckResult::Error;
      }
    }
    return checkClosedAlternativeSubPattern(S, ProjectedSubject, Pattern, State,
                                            CheckingContext);
  };

  if (DeferProjection)
    return CheckSubPattern(nullptr);

  ProjectionKey Key{Pattern->isEmpty() ? ProjectionOperation::EmptyAlternative
                                       : ProjectionOperation::ClosedAlternative,
                    Traits.Type, Pattern->isEmpty() ? 0 : Selected.front()};
  if (MatchProjection *Projection =
          findMatchProjection(CheckingContext, Subject, Key)) {
    PatternInfo.Projection = Projection;
    if (!Pattern->getSubPattern())
      return MatchPatternCheckResult::Checked;
    return CheckSubPattern(Projection->getProjectedExpr());
  }

  MatchProjection *Projection =
      createMatchProjection(S, CheckingContext, Subject, Key);
  PatternInfo.Projection = Projection;

  if (initializeAlternativeStateProjection(S, Loc, Subject, Traits, Selected,
                                           Projection, CheckingContext))
    return MatchPatternCheckResult::Error;

  if (!Pattern->getSubPattern())
    return MatchPatternCheckResult::Checked;

  ExprResult ForwardedRef = buildAlternativeHoldingRef(
      S, Loc, Subject, Projection, CheckingContext, Subject->getValueKind());
  if (ForwardedRef.isInvalid())
    return MatchPatternCheckResult::Error;
  unsigned Index = Selected.front();
  ExprResult GetCall =
      buildAlternativeTraitsGetCall(S, Loc, Traits, ForwardedRef.get(), Index);
  if (GetCall.isInvalid())
    return MatchPatternCheckResult::Error;
  if (GetCall.get()->getType()->isVoidType()) {
    GetCall = S.ActOnFinishFullExpr(GetCall.get(), Loc,
                                    /*DiscardedValue=*/false);
    if (GetCall.isInvalid())
      return MatchPatternCheckResult::Error;
    Projection->setProjectedExpr(GetCall.get());
    return CheckSubPattern(GetCall.get());
  }
  ExprValueKind ProjectedValueKind = GetCall.get()->getValueKind();
  if (ProjectedValueKind == VK_PRValue && !UsesAdvertisedTypes) {
    Projection->setProjectedExpr(GetCall.get());
    return CheckSubPattern(GetCall.get());
  }
  QualType ProjectedType;
  if (UsesAdvertisedTypes) {
    ProjectedType = getAlternativeProjectionBindingType(
        S, Loc, Traits.Domain->States[Index].Type, GetCall.get());
    if (ProjectedValueKind == VK_PRValue)
      ProjectedValueKind = VK_XValue;
  }
  ExprResult ProjectedRef = buildMatchProjectionValue(
      S, Projection, Loc, GetCall.get(), ProjectedValueKind,
      MatchProjection::ValueSource::Subject, ProjectedType);
  if (ProjectedRef.isInvalid())
    return MatchPatternCheckResult::Error;
  return CheckSubPattern(ProjectedRef.get());
}

static MatchPatternCheckResult
checkRangePattern(Sema &S, Expr *Subject, RangePattern *Pattern,
                  Sema::MatchPatternState &State) {
  ExprResult Lower = buildConstantRangeEndpoint(S, Pattern->getLower());
  ExprResult Upper = buildConstantRangeEndpoint(S, Pattern->getUpper());
  if (Lower.isInvalid() || Upper.isInvalid())
    return MatchPatternCheckResult::Error;
  if (!Subject || Subject->isTypeDependent() ||
      Lower.get()->isValueDependent() || Upper.get()->isValueDependent())
    return MatchPatternCheckResult::Checked;

  SourceLocation Loc = Pattern->getEllipsisLoc();
  QualType SubjectType = Subject->getType().getUnqualifiedType();
  if (!SubjectType->isIntegralOrEnumerationType()) {
    S.Diag(Loc, diag::err_range_pattern_not_integral)
        << /*Subject=*/1 << SubjectType;
    return MatchPatternCheckResult::Error;
  }
  ExprResult Value = S.DefaultLvalueConversion(Subject);
  if (Value.isInvalid())
    return MatchPatternCheckResult::Error;
  for (Expr *Endpoint : {Lower.get(), Upper.get()}) {
    ExprResult LHS = Value;
    ExprResult RHS = S.DefaultLvalueConversion(Endpoint);
    if (RHS.isInvalid() ||
        S.ConvertArithmeticOrEnumeralThreeWayCompareOperands(LHS, RHS, Loc)
            .isNull())
      return MatchPatternCheckResult::Error;
  }

  QualType IntegerType = SubjectType->isEnumeralType()
                             ? SubjectType->castAsEnumDecl()->getIntegerType()
                             : SubjectType;
  bool IsBool = IntegerType->isBooleanType();
  unsigned Width = IsBool ? 1 : S.Context.getIntWidth(IntegerType);
  bool IsUnsigned = IsBool || IntegerType->isUnsignedIntegerType();
  llvm::APSInt Min = llvm::APSInt::getMinValue(Width, IsUnsigned);
  llvm::APSInt Max = llvm::APSInt::getMaxValue(Width, IsUnsigned);
  llvm::APSInt LowerValue = Lower.get()->EvaluateKnownConstInt(S.Context);
  llvm::APSInt UpperValue = Upper.get()->EvaluateKnownConstInt(S.Context);
  if (llvm::APSInt::compareValues(LowerValue, Min) < 0)
    LowerValue = Min;
  if (llvm::APSInt::compareValues(UpperValue, Max) > 0)
    UpperValue = Max;
  bool IsEmpty = llvm::APSInt::compareValues(LowerValue, UpperValue) > 0;
  MatchPatternInfo &Info = State.get(Pattern);
  if (!IsEmpty) {
    LowerValue = LowerValue.extOrTrunc(Width);
    LowerValue.setIsUnsigned(IsUnsigned);
    UpperValue = UpperValue.extOrTrunc(Width);
    UpperValue.setIsUnsigned(IsUnsigned);
  }
  auto *Range = new (S.Context) MatchIntegralRangeTest{LowerValue, UpperValue};
  S.Context.addDestruction(Range);
  Info.IntegralRange = Range;
  if (IsEmpty) {
    Info.Condition =
        new (S.Context) CXXBoolLiteralExpr(false, S.Context.BoolTy, Loc);
    return MatchPatternCheckResult::Checked;
  }

  // Unsigned subtraction performs one subject read and avoids signed overflow,
  // including ranges spanning the entire signed domain.
  QualType PromotedType = S.Context.isPromotableIntegerType(IntegerType)
                              ? S.Context.getPromotedIntegerType(IntegerType)
                              : IntegerType;
  QualType UnsignedType = S.Context.getCorrespondingUnsignedType(PromotedType);
  unsigned UnsignedWidth = S.Context.getIntWidth(UnsignedType);
  llvm::APInt LowerBits = LowerValue.extOrTrunc(UnsignedWidth);
  llvm::APInt Span = UpperValue.extOrTrunc(UnsignedWidth) - LowerBits;
  Value = S.BuildCXXNamedCast(
      Loc, tok::kw_static_cast,
      S.Context.getTrivialTypeSourceInfo(UnsignedType, Loc), Value.get(),
      SourceRange(Loc, Loc), SourceRange(Loc, Loc));
  if (Value.isInvalid())
    return MatchPatternCheckResult::Error;
  Expr *LowerLiteral =
      IntegerLiteral::Create(S.Context, LowerBits, UnsignedType, Loc);
  ExprResult Difference =
      S.CreateBuiltinBinOp(Loc, BO_Sub, Value.get(), LowerLiteral);
  if (Difference.isInvalid())
    return MatchPatternCheckResult::Error;
  Expr *SpanLiteral =
      IntegerLiteral::Create(S.Context, Span, UnsignedType, Loc);
  ExprResult Condition =
      S.CreateBuiltinBinOp(Loc, BO_LE, Difference.get(), SpanLiteral);
  if (Condition.isInvalid())
    return MatchPatternCheckResult::Error;
  Info.Condition = Condition.get();
  return MatchPatternCheckResult::Checked;
}

Sema::MatchPatternCheckResult Sema::CheckCompleteMatchPatternImpl(
    Expr *Subject, MatchPattern *Pattern, MatchPatternState &State,
    MatchPatternCheckingContext *CheckingContext) {
  bool PatternIsInstantiationDependent = static_cast<bool>(
      Pattern->getDependence() & ExprDependence::Instantiation);
  if (Subject && PatternIsInstantiationDependent &&
      Pattern->getMatchPatternClass() ==
          MatchPattern::DecompositionPatternClass &&
      llvm::any_of(Pattern->children(), [](MatchPattern *Child) {
        return isDecompositionPatternPack(Child) &&
               !isArityInferredDecompositionPack(Child);
      }))
    return CheckCompleteMatchPattern(nullptr, Pattern, State);
  if (Subject && PatternIsInstantiationDependent &&
      Pattern->getMatchPatternClass() ==
          MatchPattern::DeclarationPatternClass)
    return CheckCompleteMatchPattern(nullptr, Pattern, State);
  if (Subject && Subject->isTypeDependent() &&
      Pattern->getMatchPatternClass() !=
          MatchPattern::DeclarationPatternClass)
    return CheckCompleteMatchPattern(nullptr, Pattern, State);
  SourceLocation Loc = Pattern->getBeginLoc();
  Scope *S = getCurScope();
  switch (Pattern->getMatchPatternClass()) {
  case MatchPattern::WildcardPatternClass:
    break;
  case MatchPattern::RangePatternClass:
    return checkRangePattern(*this, Subject, cast<RangePattern>(Pattern),
                             State);
  case MatchPattern::ExpressionPatternClass: {
    // Subject is dependent.
    if (!Subject)
      return MatchPatternCheckResult::Checked;
    ExpressionPattern *P = static_cast<ExpressionPattern *>(Pattern);
    MatchPatternInfo &PatternInfo = State.get(P);
    if (P->getExpr()->isTypeDependent()) {
      ExprResult Cond = ActOnBinOp(S, Loc, tok::TokenKind::equalequal,
                                   P->getExpr(), Subject);
      if (Cond.isInvalid())
        return MatchPatternCheckResult::Error;
      PatternInfo.Condition = Cond.get();
      break;
    }
    if (classifyAlternativeValuePattern(*this, Subject, P, PatternInfo,
                                        CheckingContext))
      return MatchPatternCheckResult::Error;
    if (PatternInfo.TestKind == MatchPatternTestKind::AlternativeDiscriminator)
      break;

    ExprResult ConstantPattern =
        buildConstantPatternValue(*this, P->getExpr(), /*Diagnose=*/false);
    Expr *PatternValue =
        ConstantPattern.isUsable() ? ConstantPattern.get() : P->getExpr();
    std::optional<MatchPatternTestKind> Kind;
    bool HasStructuralOperands =
        hasStructuralValuePatternOperands(Subject, PatternValue);
    if (HasStructuralOperands) {
      if (isViableExpressionPatternCondition(
              *this, S, Loc, Subject, PatternValue,
              MatchPatternTestKind::StructuralEquality))
        Kind = MatchPatternTestKind::StructuralEquality;
    } else {
      if (isViableExpressionPatternCondition(*this, S, Loc, Subject,
                                             PatternValue,
                                             MatchPatternTestKind::Equality))
        Kind = MatchPatternTestKind::Equality;
      else if (isViableExpressionPatternCondition(
                   *this, S, Loc, Subject, PatternValue,
                   MatchPatternTestKind::Invocation))
        Kind = MatchPatternTestKind::Invocation;
    }

    if (!Kind) {
      Diag(Loc, HasStructuralOperands
                    ? diag::err_expression_pattern_incompatible_builtin_operands
                    : diag::err_expression_pattern_not_testable)
          << P->getExpr()->getType() << Subject->getType()
          << P->getExpr()->getSourceRange();
      return MatchPatternCheckResult::Error;
    }

    ExprResult Cond = buildExpressionPatternCondition(
        *this, S, Loc, Subject, PatternValue, *Kind);
    if (Cond.isInvalid())
      return MatchPatternCheckResult::Error;
    PatternInfo.Condition = Cond.get();
    PatternInfo.TestKind = *Kind;
    if (*Kind == MatchPatternTestKind::StructuralEquality) {
      const auto *Comparison = cast<BinaryOperator>(Cond.get());
      Expr::EvalResult Value;
      if (Comparison->getLHS()->getType()->isIntegralOrEnumerationType() &&
          !Comparison->getRHS()->isValueDependent() &&
          Comparison->getRHS()->EvaluateAsInt(Value, Context)) {
        llvm::APSInt Compared = Value.Val.getInt().extOrTrunc(
            Context.getIntWidth(Comparison->getRHS()->getType()));
        Compared.setIsUnsigned(Comparison->getRHS()
                                   ->getType()
                                   ->isUnsignedIntegerOrEnumerationType());
        auto *Test = new (Context)
            MatchIntegralPatternTest{Comparison, std::move(Compared)};
        Context.addDestruction(Test);
        PatternInfo.IntegralTest = Test;
      }
    }
    break;
  }
  case MatchPattern::ParenPatternClass: {
    auto *P = static_cast<ParenPattern *>(Pattern);
    return CheckCompleteMatchPattern(Subject, P->getSubPattern(), State,
                                     CheckingContext);
  }
  case MatchPattern::DeclarationPatternClass: {
    auto *P = static_cast<DeclarationPattern *>(Pattern);
    VarDecl *VD = P->getDeclaration();
    if (CheckingContext && CheckingContext->isDeferring() &&
        VD->getType()->getContainedAutoType()) {
      if (auto *DD = dyn_cast<DecompositionDecl>(VD);
          DD && Subject && !Subject->isTypeDependent() &&
          !isDecompositionDeclarationPatternApplicable(*this, DD, Subject)) {
        AddInitializerToDecl(DD, Subject, /*DirectInit=*/false);
        return MatchPatternCheckResult::Error;
      }
      Subject = nullptr;
    }
    if (!Subject) {
      ParsingInitForAutoVars.erase(VD);
      if (auto *DD = dyn_cast<DecompositionDecl>(VD))
        for (BindingDecl *Binding : DD->all_bindings())
          ParsingInitForAutoVars.erase(Binding);
      if (VD->getType()->getContainedAutoType() && !VD->isParameterPack()) {
        VD->setType(SubstAutoTypeDependent(VD->getType()));
        VD->setTypeSourceInfo(
            SubstAutoTypeSourceInfoDependent(VD->getTypeSourceInfo()));
      }
      if (auto *DD = dyn_cast<DecompositionDecl>(VD))
        CheckCompleteDecompositionDeclaration(DD);
      return MatchPatternCheckResult::Checked;
    }

    auto *Decomposition = dyn_cast<DecompositionDecl>(VD);
    if (isReusableDecompositionDeclaration(VD)) {
      unsigned Arity = llvm::range_size(Decomposition->flat_bindings());
      if (!Subject->isTypeDependent() &&
          llvm::any_of(Decomposition->bindings(), [](BindingDecl *Binding) {
            return Binding->isParameterPack();
          }))
        if (UnsignedOrNone Count =
                GetDecompositionElementCount(Subject->getType(), Loc))
          Arity = *Count;
      if (MatchProjection *Projection = findMatchProjection(
              CheckingContext, Subject,
              {ProjectionOperation::Decomposition, {}, Arity})) {
        State.get(P).Projection = Projection;
        DecompositionDecl *Canonical = Projection->getDecomposedDecl();
        Decomposition->setType(Canonical->getType());
        if (llvm::any_of(Decomposition->bindings(), [](BindingDecl *Binding) {
              return Binding->isParameterPack() && !Binding->getBinding();
            })) {
          CheckCompleteDecompositionDeclaration(Decomposition);
          if (Decomposition->isInvalidDecl())
            return MatchPatternCheckResult::Error;
        }
        for (auto [Alias, Binding] :
             llvm::zip(Decomposition->bindings(), Canonical->bindings())) {
          if (Alias->isParameterPack()) {
            assert(Binding->isParameterPack());
            ArrayRef<BindingDecl *> AliasPack = Alias->getBindingPackDecls();
            ArrayRef<BindingDecl *> CanonicalPack =
                Binding->getBindingPackDecls();
            assert(AliasPack.size() == CanonicalPack.size());
            for (auto [AliasPackBinding, CanonicalPackBinding] :
                 llvm::zip(AliasPack, CanonicalPack)) {
              Expr *CanonicalRef = BuildDeclRefExpr(
                  CanonicalPackBinding, CanonicalPackBinding->getType(),
                  VK_LValue, AliasPackBinding->getLocation());
              AliasPackBinding->setBinding(CanonicalPackBinding->getType(),
                                           CanonicalRef);
              AliasPackBinding->setDecomposedDecl(Canonical);
            }
            Alias->setDecomposedDecl(Canonical);
          } else {
            Expr *CanonicalRef = BuildDeclRefExpr(
                Binding, Binding->getType(), VK_LValue, Alias->getLocation());
            Alias->setBinding(Binding->getType(), CanonicalRef);
            Alias->setDecomposedDecl(Canonical);
          }
          if (DecompositionDecl *Nested = Alias->getNestedDecomposition())
            if (CheckCompleteNestedDecompositionDeclaration(Nested, Alias,
                                                            Decomposition))
              return MatchPatternCheckResult::Error;
        }
        FinalizeDeclaration(Decomposition);
        return MatchPatternCheckResult::Checked;
      }

      MatchProjection *Projection = createMatchProjection(
          *this, CheckingContext, Subject,
          {ProjectionOperation::Decomposition, {}, Arity});
      State.get(P).Projection = Projection;
    }

    QualType PatternType = VD->getType();
    bool IsApplicable = true;
    if (!Subject->isTypeDependent() && PatternType->getContainedAutoType()) {
      QualType DeducedType =
          deduceApplicableDeclarationPatternType(*this, VD, Subject);
      IsApplicable = !DeducedType.isNull() &&
                     (!Decomposition ||
                      isDecompositionDeclarationPatternApplicable(
                          *this, Decomposition, Subject));
      if (IsApplicable)
        VD->setType(DeducedType);
      else if (CheckingContext && CheckingContext->isCheckingCandidate())
        return MatchPatternCheckResult::NotViable;
    } else if (!Subject->isTypeDependent()) {
      if (!isDeclarationPatternApplicable(*this, Subject, PatternType)) {
        switch (buildDeclarationLikeCastProjection(
            *this, Subject, P, PatternType, State, CheckingContext)) {
        case CastProjectionResult::Success:
          Subject = State.get(P).Projection->getProjectedExpr();
          break;
        case CastProjectionResult::NotApplicable:
          Diag(P->getBeginLoc(), diag::err_declaration_pattern_not_applicable)
              << PatternType << Subject->getType();
          VD->setInvalidDecl();
          return MatchPatternCheckResult::Error;
        case CastProjectionResult::Error:
          VD->setInvalidDecl();
          return MatchPatternCheckResult::Error;
        }
      }
    }

    auto Initialize = [&] {
      AddInitializerToDecl(VD, Subject, /*DirectInit=*/false);
      FinalizeDeclaration(VD);
      return hasFailedVariableInitialization(VD);
    };
    if (IsApplicable) {
      // Candidate omission is analogous to overload candidate viability. Once
      // the declaration selector applies, ordinary initialization failures do
      // not cause matching to retry a later arm.
      NonSFINAEContext NonSFINAE(*this);
      if (Initialize())
        return MatchPatternCheckResult::Error;
    } else if (Initialize()) {
      return MatchPatternCheckResult::Error;
    }
    if (MatchProjection *Projection = State.get(P).Projection)
      Projection->setDecomposedDecl(Decomposition);
    break;
  }
  case MatchPattern::TypePatternClass: {
    auto *P = static_cast<TypePattern *>(Pattern);
    if (!Subject || Subject->isTypeDependent() ||
        (CheckingContext && CheckingContext->isDeferring() &&
         P->getType()->getContainedAutoType()))
      return MatchPatternCheckResult::Checked;

    QualType PatternType = P->getType();
    if (PatternType->getContainedAutoType()) {
      QualType DeducedType;
      TemplateDeductionInfo DeductionInfo(Subject->getExprLoc());
      if (DeduceAutoType(P->getTypeSourceInfo()->getTypeLoc(), Subject,
                         DeducedType, DeductionInfo) !=
          TemplateDeductionResult::Success)
        return MatchPatternCheckResult::Error;
      PatternType = DeducedType;
    } else if (PatternType->isDependentType()) {
      return MatchPatternCheckResult::Checked;
    }

    MatchPatternInfo &Info = State.get(P);
    auto CheckInitialization = [&](Expr *Initializer) {
      NonSFINAEContext NonSFINAE(*this);
      VarDecl *Declaration =
          BuildVarDecl(*this, P->getBeginLoc(), PatternType, Initializer);
      return hasFailedVariableInitialization(Declaration);
    };
    if (Subject->getType()->isVoidType()) {
      if (!PatternType->isVoidType()) {
        Diag(P->getBeginLoc(), diag::err_type_pattern_not_applicable)
            << PatternType << Subject->getType();
        return MatchPatternCheckResult::Error;
      }
      Info.TypePatternResolved = true;
      return MatchPatternCheckResult::Checked;
    }

    if (isDeclarationPatternApplicable(*this, Subject, PatternType)) {
      if (CheckInitialization(Subject))
        return MatchPatternCheckResult::Error;
      Info.TypePatternResolved = true;
      return MatchPatternCheckResult::Checked;
    }

    switch (buildDeclarationLikeCastProjection(*this, Subject, P, PatternType,
                                               State, CheckingContext)) {
    case CastProjectionResult::Success:
      if (PatternType->isVoidType()) {
        Info.TypePatternResolved = true;
        return MatchPatternCheckResult::Checked;
      }
      if (isDeclarationPatternApplicable(
              *this, Info.Projection->getProjectedExpr(), PatternType)) {
        if (CheckInitialization(Info.Projection->getProjectedExpr()))
          return MatchPatternCheckResult::Error;
        Info.TypePatternResolved = true;
        return MatchPatternCheckResult::Checked;
      }
      Info.Projection = nullptr;
      [[fallthrough]];
    case CastProjectionResult::NotApplicable:
      Diag(P->getBeginLoc(), diag::err_type_pattern_not_applicable)
          << PatternType << Subject->getType();
      return MatchPatternCheckResult::Error;
    case CastProjectionResult::Error:
      return MatchPatternCheckResult::Error;
    }
    break;
  }
  case MatchPattern::AndPatternClass: {
    auto *P = static_cast<AndPattern *>(Pattern);
    for (MatchPattern *Conjunct : P->conjuncts()) {
      auto Result =
          CheckCompleteMatchPattern(Subject, Conjunct, State, CheckingContext);
      if (Result != MatchPatternCheckResult::Checked)
        return Result;
    }
    break;
  }
  case MatchPattern::OrPatternClass: {
    auto *P = static_cast<OrPattern *>(Pattern);
    SmallVector<unsigned char, 4> Viable(P->alternatives().size(), 0);
    bool NeedsSelectedAlternative =
        MatchAlternativeSelectionPlan::isRequired(P);

    // Alternative projection and declaration initialization belong to the
    // selected alternative. Defer such or-patterns so each viable child
    // receives its own semantic arm instantiation.
    if (Subject && NeedsSelectedAlternative && CheckingContext) {
      SmallVector<unsigned, 4> Alternatives;
      for (unsigned I = 0; I != P->alternatives().size(); ++I)
        Alternatives.push_back(I);
      if (CheckingContext->isDeferring()) {
        for (auto [I, Alternative] : llvm::enumerate(P->alternatives())) {
          auto Result = CheckCompleteMatchPattern(nullptr, Alternative, State,
                                                  CheckingContext);
          if (Result != MatchPatternCheckResult::Checked)
            return Result;
          Viable[I] = 1;
        }
        CheckingContext->AlternativeChoices.push_back(
            {Alternatives, Alternatives.front()});
      } else {
        std::optional<unsigned> Chosen =
            CheckingContext->selectAlternative(Alternatives);
        if (!Chosen)
          return MatchPatternCheckResult::Error;
        auto Result = CheckCompleteMatchPattern(
            Subject, P->alternatives()[*Chosen], State, CheckingContext);
        if (Result != MatchPatternCheckResult::Checked)
          return Result;
        Viable[*Chosen] = 1;
      }
    } else {
      for (auto [I, Alternative] : llvm::enumerate(P->alternatives())) {
        if (!Subject) {
          auto Result = CheckCompleteMatchPattern(nullptr, Alternative, State,
                                                  CheckingContext);
          if (Result != MatchPatternCheckResult::Checked)
            return Result;
          Viable[I] = 1;
          continue;
        }

        MatchPatternCheckingTransaction Transaction(CheckingContext, &State);
        MatchPatternCheckResult Result;
        bool SubstitutionFailure;
        {
          SFINAETrap Trap(*this, /*WithAccessChecking=*/true);
          Result = CheckCompleteMatchPattern(Subject, Alternative, State,
                                             CheckingContext);
          SubstitutionFailure = Trap.hasErrorOccurred();
        }
        if (Result == MatchPatternCheckResult::Checked) {
          Transaction.commit();
          Viable[I] = 1;
          continue;
        }
        if (!SubstitutionFailure)
          return Result;
      }
    }

    unsigned ViableCount = llvm::count(Viable, 1);
    if (!ViableCount) {
      Diag(P->getBeginLoc(), diag::err_or_pattern_no_viable_alternative)
          << Subject->getType();
      return MatchPatternCheckResult::Error;
    }

    unsigned char *Storage = Context.Allocate<unsigned char>(Viable.size());
    llvm::copy(Viable, Storage);
    State.get(P).ViableOrAlternatives = {Storage, Viable.size()};
    break;
  }
  case MatchPattern::AlternativePatternClass: {
    AlternativePattern *P = static_cast<AlternativePattern *>(Pattern);
    if (!Subject) {
      if (P->isTypeSelected()) {
        auto Result =
            CheckCompleteMatchPattern(nullptr, P->getSelector(), State);
        if (Result != MatchPatternCheckResult::Checked)
          return Result;
      }
      if (!P->getSubPattern())
        return MatchPatternCheckResult::Checked;
      return CheckCompleteMatchPattern(nullptr, P->getSubPattern(), State);
    }
    return checkBracedAlternativePattern(*this, Subject, P, State,
                                         CheckingContext);
  }
  case MatchPattern::DecompositionPatternClass: {
    DecompositionPattern *P = static_cast<DecompositionPattern *>(Pattern);
    size_t SavedProjectionPathSize =
        CheckingContext ? CheckingContext->CurrentProjectionPath.size() : 0;
    llvm::scope_exit RestoreProjectionPath([&] {
      if (CheckingContext)
        CheckingContext->CurrentProjectionPath.resize(SavedProjectionPathSize);
    });
    MatchPattern *Pack = getDecompositionSubpatternPack(P);
    auto *DeclarationPack =
        Pack ? dyn_cast<DeclarationPattern>(Pack->IgnoreParens()) : nullptr;
    if (DeclarationPack)
      ParsingInitForAutoVars.erase(DeclarationPack->getDeclaration());
    if (!Subject) {
      for (MatchPattern *C : P->children()) {
        if (C == Pack)
          continue;
        auto Result = CheckCompleteMatchPattern(nullptr, C, State);
        if (Result != MatchPatternCheckResult::Checked)
          return Result;
      }
      return MatchPatternCheckResult::Checked;
    }

    if (NamespaceDecl *Ranges = lookupRangeDecompositionProtocol(
            *this, Subject->getType(), P->getBeginLoc()))
      return checkRangeDecompositionPattern(*this, Ranges, Subject, P, Pack,
                                            State, CheckingContext);

    unsigned Arity = P->getNumPatterns();
    ArrayRef<MatchPattern *> Patterns = P->patterns();
    if (Pack) {
      UnsignedOrNone ElementCount = GetDecompositionElementCount(
          Subject->getType().getNonReferenceType(), P->getBeginLoc());
      if (!ElementCount) {
        Diag(P->getBeginLoc(), diag::err_decomp_pattern_unbindable_type)
            << Subject->getType().getNonReferenceType();
        return MatchPatternCheckResult::Error;
      }
      unsigned FixedPatterns = P->getNumPatterns() - 1;
      if (*ElementCount < FixedPatterns) {
        Diag(P->getBeginLoc(), diag::err_decomp_pattern_pack_too_small)
            << Subject->getType().getNonReferenceType() << *ElementCount
            << FixedPatterns;
        return MatchPatternCheckResult::Error;
      }
      Arity = *ElementCount;
      Patterns =
          expandDecompositionSubpatternPack(*this, P, Pack, Arity, State);
    }
    if (MatchProjection *Projection = findMatchProjection(
            CheckingContext, Subject,
            {ProjectionOperation::Decomposition, {}, Arity})) {
      DecompositionDecl *Decomposed = Projection->getDecomposedDecl();
      State.get(P).Projection = Projection;
      SmallVector<BindingDecl *, 8> Bindings;
      llvm::append_range(Bindings, Decomposed->flat_bindings());
      for (auto [Binding, Child] : llvm::zip(Bindings, Patterns)) {
        Expr *Element = getDecompositionElement(*this, Subject, Binding);
        auto Result = checkDecompositionSubpattern(*this, Element, Child, State,
                                                   CheckingContext,
                                                   DeclarationPack != nullptr);
        if (Result != MatchPatternCheckResult::Checked)
          return Result;
        if (CheckingContext)
          appendProjectionPath(Child, CheckingContext->CurrentProjectionPath,
                               State);
      }
      return MatchPatternCheckResult::Checked;
    }
    MatchProjection *Projection =
        createMatchProjection(*this, CheckingContext, Subject,
                              {ProjectionOperation::Decomposition, {}, Arity});
    State.get(P).Projection = Projection;
    QualType Type = Context.getAutoRRefDeductType();
    TypeSourceInfo *TInfo = Context.getTrivialTypeSourceInfo(Type, Loc);
    SmallVector<BindingDecl *, 8> Bindings;
    Bindings.reserve(Arity);
    for (MatchPattern *C : Patterns) {
      BindingDecl *BD = BindingDecl::Create(
          Context, CurContext, C->getBeginLoc(), nullptr, QualType());
      BD->setImplicit();
      Bindings.push_back(BD);
    }
    DecompositionDecl *Decomposed = DecompositionDecl::Create(
        Context, CurContext, Loc, Loc, Loc, Type, TInfo, SC_None, Bindings);
    Projection->setDecomposedDecl(Decomposed);
    Decomposed->setImplicit();
    // TODO: Consider ActOnInitializerError
    AddInitializerToDecl(Decomposed, Subject, /*DirectInit=*/false);
    if (Decomposed->isInvalidDecl()) {
      return MatchPatternCheckResult::Error;
    }
    if (isMatchSubjectProductType(Subject->getType())) {
      for (BindingDecl *Binding : Bindings) {
        const auto *Member =
            cast<MemberExpr>(Binding->getBinding()->IgnoreParenImpCasts());
        auto *Field = cast<FieldDecl>(Member->getMemberDecl());
        ExprResult DirectBinding = BuildFieldReferenceExpr(
            Subject, /*IsArrow=*/false, Binding->getLocation(), CXXScopeSpec(),
            Field, DeclAccessPair::make(Field, Field->getAccess()),
            DeclarationNameInfo(Field->getDeclName(), Binding->getLocation()));
        if (DirectBinding.isInvalid())
          return MatchPatternCheckResult::Error;
        Binding->setBinding(Binding->getType(), DirectBinding.get());
      }
    }
    unsigned I = 0;
    for (MatchPattern *C : Patterns) {
      BindingDecl *BD = Bindings[I];
      Expr *Element = getDecompositionElement(*this, Subject, BD);
      auto Result = checkDecompositionSubpattern(*this, Element, C, State,
                                                 CheckingContext,
                                                 DeclarationPack != nullptr);
      if (Result != MatchPatternCheckResult::Checked)
        return Result;
      if (CheckingContext)
        appendProjectionPath(C, CheckingContext->CurrentProjectionPath, State);
      ++I;
    }
    break;
  }
  }
  return MatchPatternCheckResult::Checked;
}

static bool isMatchSubjectProductPattern(MatchPattern *Pattern) {
  Pattern = Pattern->IgnoreParens();
  if (isa<DecompositionPattern, WildcardPattern>(Pattern))
    return true;
  if (auto *Declaration = dyn_cast<DeclarationPattern>(Pattern))
    return isa<DecompositionDecl>(Declaration->getDeclaration());
  if (auto *Or = dyn_cast<OrPattern>(Pattern))
    return llvm::all_of(Or->alternatives(), isMatchSubjectProductPattern);
  if (auto *And = dyn_cast<AndPattern>(Pattern))
    return llvm::all_of(And->conjuncts(), isMatchSubjectProductPattern);
  return false;
}

Sema::MatchPatternCheckResult
Sema::CheckCompleteMatchPattern(Expr *Subject, MatchPattern *Pattern,
                                MatchPatternState &State,
                                MatchPatternCheckingContext *CheckingContext) {
  if (Subject && isMatchSubjectProductType(Subject->getType()) &&
      !isMatchSubjectProductPattern(Pattern)) {
    DiscardUninitializedMatchPatternDeclarations(Pattern);
    Diag(Pattern->getBeginLoc(), diag::err_match_multiple_subject_pattern)
        << Pattern->getSourceRange();
    return MatchPatternCheckResult::Error;
  }
  if (!State.CheckedBindingReferences) {
    State.CheckedBindingReferences = true;
    if (checkPatternBindingReferences(*this, Pattern))
      return MatchPatternCheckResult::Error;
  }
  bool CheckAndPatternMoves = !State.CheckedAndPatternMoves;
  State.CheckedAndPatternMoves = true;
  State.get(Pattern);
  MatchPatternCheckResult Result =
      CheckCompleteMatchPatternImpl(Subject, Pattern, State, CheckingContext);
  if (Result == MatchPatternCheckResult::Checked && CheckAndPatternMoves)
    CheckAndMatchPattern(Pattern);
  if (Result != MatchPatternCheckResult::Checked)
    DiscardUninitializedMatchPatternDeclarations(Pattern);
  return Result;
}

void Sema::DiscardUninitializedMatchPatternDeclarations(
    MatchPattern *Pattern) {
  forEachPatternDeclaration(Pattern, [&](MatchPattern *, VarDecl *VD) {
    ParsingInitForAutoVars.erase(VD);
    if (auto *DD = dyn_cast<DecompositionDecl>(VD))
      for (BindingDecl *Binding : DD->all_bindings())
        ParsingInitForAutoVars.erase(Binding);
  });
}

bool Sema::isMatchPatternIrrefutable(MatchPattern *Pattern,
                                     const MatchPatternState &State) {
  const MatchPatternInfo *Info = State.find(Pattern);
  switch (Pattern->getMatchPatternClass()) {
  case MatchPattern::WildcardPatternClass:
    return true;

  case MatchPattern::ExpressionPatternClass:
  case MatchPattern::RangePatternClass:
    return false;

  case MatchPattern::ParenPatternClass:
    return isMatchPatternIrrefutable(
        cast<ParenPattern>(Pattern)->getSubPattern(), State);

  case MatchPattern::TypePatternClass:
    if (!Info || !Info->TypePatternResolved)
      return false;
    [[fallthrough]];
  case MatchPattern::DeclarationPatternClass:
    return !Info || !Info->Projection ||
           Info->Projection->getKind() != MatchProjection::CastProjection;

  case MatchPattern::AndPatternClass:
    return llvm::all_of(cast<AndPattern>(Pattern)->conjuncts(),
                        [&](MatchPattern *Child) {
                          return isMatchPatternIrrefutable(Child, State);
                        });

  case MatchPattern::OrPatternClass: {
    auto *Or = cast<OrPattern>(Pattern);
    if (!Info || Info->ViableOrAlternatives.empty())
      return false;
    for (auto [Viable, Alternative] :
         llvm::zip(Info->ViableOrAlternatives, Or->alternatives()))
      if (Viable && isMatchPatternIrrefutable(Alternative, State))
        return true;
    return false;
  }

  case MatchPattern::AlternativePatternClass: {
    auto *Alternative = cast<AlternativePattern>(Pattern);
    if (!Info || Info->IsOpenAlternative ||
        (Info->Projection && Info->Alternatives))
      return false;
    if (Alternative->isTypeSelected() &&
        !isMatchPatternIrrefutable(Alternative->getSelector(), State))
      return false;
    return !Alternative->getSubPattern() ||
           isMatchPatternIrrefutable(Alternative->getSubPattern(), State);
  }

  case MatchPattern::DecompositionPatternClass:
    return llvm::all_of(
        getDecompositionPatterns(cast<DecompositionPattern>(Pattern), State),
        [&](MatchPattern *Child) {
          return isMatchPatternIrrefutable(Child, State);
        });
  }
  llvm_unreachable("unknown match pattern kind");
}
