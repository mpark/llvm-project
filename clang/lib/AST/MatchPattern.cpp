//===- MatchPattern.cpp - MatchPattern AST Node Implementation ------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements the MatchPattern class and pattern subclasses.
//
//===----------------------------------------------------------------------===//

#include "clang/AST/MatchPattern.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Expr.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include <algorithm>

using namespace clang;

MatchPattern *MatchPattern::IgnoreParens() {
  MatchPattern *Pattern = this;
  while (auto *Paren = dyn_cast<ParenPattern>(Pattern))
    Pattern = Paren->getSubPattern();
  return Pattern;
}

const MatchPattern *MatchPattern::IgnoreParens() const {
  return const_cast<MatchPattern *>(this)->IgnoreParens();
}

bool MatchPattern::requiresTemplateRegion() const {
  if (const auto *Declaration = dyn_cast<DeclarationPattern>(this)) {
    const VarDecl *VD = Declaration->getDeclaration();
    if (VD->isParameterPack())
      return true;
    if (auto *DD = dyn_cast<DecompositionDecl>(VD))
      if (llvm::any_of(DD->all_source_bindings(), [](BindingDecl *Binding) {
            return Binding->isParameterPack();
          }))
        return true;
    return VD->getTypeSourceInfo()->getType()->getContainedAutoType();
  }
  if (const auto *Type = dyn_cast<TypePattern>(this))
    return Type->getType()->getContainedAutoType();
  if (const auto *Or = dyn_cast<OrPattern>(this))
    if (!Or->hasCommonBindingTypes())
      return true;
  return llvm::any_of(children(), [](const MatchPattern *Child) {
    return Child->requiresTemplateRegion();
  });
}

bool OrPattern::hasCommonBindingTypes() const {
  return llvm::all_of(Bindings, [](const VarDecl *Binding) {
    return !Binding->isParameterPack() &&
           !Binding->getType()->isSpecificBuiltinType(BuiltinType::Dependent);
  });
}

void *MatchProjection::operator new(size_t Bytes, const ASTContext &C,
                                    unsigned Alignment) {
  return ::operator new(Bytes, C, Alignment);
}

MatchPatternInstantiation *
MatchPatternInstantiation::Create(const ASTContext &Ctx, MatchPattern *Pattern,
                                  ArrayRef<MatchPatternInfo> Infos) {
  void *Mem = Ctx.Allocate(totalSizeToAlloc<MatchPatternInfo>(Infos.size()),
                           alignof(MatchPatternInstantiation));
  auto *Result = new (Mem) MatchPatternInstantiation(Pattern, Infos.size());
  std::uninitialized_copy(Infos.begin(), Infos.end(),
                          Result->getTrailingObjects());
  return Result;
}

const MatchPatternInfo *
MatchPatternInstantiation::find(const MatchPattern *P) const {
  for (const MatchPatternInfo &Info : infos())
    if (Info.Pattern == P)
      return &Info;
  return nullptr;
}

ArrayRef<MatchPattern *> MatchPatternInstantiation::getDecompositionPatterns(
    const DecompositionPattern *P) const {
  if (const MatchPatternInfo *Info = find(P); Info && Info->HasExpandedPatterns)
    return Info->ExpandedPatterns;
  return P->patterns();
}

bool MatchPatternInstantiation::isViableOrAlternative(const OrPattern *P,
                                                      unsigned Index) const {
  const MatchPatternInfo *Info = find(P);
  return !Info || Info->ViableOrAlternatives.empty() ||
         Info->ViableOrAlternatives[Index];
}

void MatchPatternInstantiation::setBindingAliases(
    const ASTContext &Ctx, ArrayRef<MatchBindingAlias> Aliases) {
  BindingAliases = Aliases.copy(Ctx);
}

const ValueDecl *
MatchPatternInstantiation::getBindingDeclaration(const ValueDecl *Value) const {
  for (const MatchBindingAlias &Alias : BindingAliases)
    if (Alias.Value == Value)
      return Alias.Declaration;
  return Value;
}

bool clang::traverseMatchPatternChildren(
    const MatchPattern *Pattern, const MatchPatternInstantiation *Instantiation,
    llvm::function_ref<bool(const MatchPattern *)> VisitChild) {
  if (Instantiation) {
    if (const auto *Or = dyn_cast<OrPattern>(Pattern)) {
      for (auto [I, Alternative] : llvm::enumerate(Or->alternatives()))
        if (Instantiation->isViableOrAlternative(Or, I) &&
            !VisitChild(Alternative))
          return false;
      return true;
    }
    if (const auto *Decomposition = dyn_cast<DecompositionPattern>(Pattern))
      return llvm::all_of(
          Instantiation->getDecompositionPatterns(Decomposition), VisitChild);
  }
  return llvm::all_of(Pattern->children(), VisitChild);
}

bool clang::anyMatchPattern(
    const MatchPattern *Pattern, const MatchPatternInstantiation *Instantiation,
    llvm::function_ref<bool(const MatchPattern *)> Predicate) {
  return Predicate(Pattern) ||
         !traverseMatchPatternChildren(
             Pattern, Instantiation, [&](const MatchPattern *Child) {
               return !anyMatchPattern(Child, Instantiation, Predicate);
             });
}

void clang::visitMatchPatternBindings(
    MatchPattern *Pattern, const MatchPatternInstantiation *Instantiation,
    llvm::function_ref<void(ValueDecl *)> VisitBinding) {
  if (auto *Declaration = dyn_cast<DeclarationPattern>(Pattern)) {
    VarDecl *Variable = Declaration->getDeclaration();
    if (auto *Decomposition = dyn_cast<DecompositionDecl>(Variable)) {
      for (BindingDecl *Binding : Decomposition->leaf_bindings())
        if (Binding->getDeclName())
          VisitBinding(Binding);
    } else if (Variable->getDeclName()) {
      VisitBinding(Variable);
    }
    return;
  }

  if (auto *Or = dyn_cast<OrPattern>(Pattern)) {
    if (!Instantiation) {
      for (VarDecl *Binding : Or->bindings())
        VisitBinding(Binding);
      return;
    }
  }
  traverseMatchPatternChildren(
      Pattern, Instantiation, [&](const MatchPattern *Child) {
        visitMatchPatternBindings(const_cast<MatchPattern *>(Child),
                                  Instantiation, VisitBinding);
        return true;
      });
}

void clang::visitMatchPatternEvaluation(
    const MatchPattern *Pattern, const MatchPatternInstantiation *Instantiation,
    llvm::function_ref<void(const Decl *)> VisitDecl,
    llvm::function_ref<void(const Stmt *)> VisitStmt) {
  llvm::SmallPtrSet<const Decl *, 8> VisitedDecls;
  llvm::SmallPtrSet<const Stmt *, 16> VisitedStmts;

  auto VisitStatement = [&](const Stmt *S) {
    if (S && VisitedStmts.insert(S).second)
      VisitStmt(S);
  };
  auto VisitDeclaration = [&](const Decl *D) {
    SmallVector<const Decl *, 4> Worklist{D};
    while (!Worklist.empty()) {
      const Decl *Current = Worklist.pop_back_val();
      if (!Current || !VisitedDecls.insert(Current).second)
        continue;
      VisitDecl(Current);
      if (const auto *VD = dyn_cast<VarDecl>(Current))
        VisitStatement(VD->getInit());
      if (const auto *DD = dyn_cast<DecompositionDecl>(Current))
        for (const BindingDecl *Binding : DD->all_bindings()) {
          VisitStatement(Binding->getBinding());
          Worklist.push_back(Binding->getHoldingVar());
        }
    }
  };

  auto VisitPattern = [&](const MatchPattern *P, auto &Recurse) -> void {
    if (const auto *Expression = dyn_cast<ExpressionPattern>(P))
      VisitStatement(Expression->getExpr());
    else if (const auto *Range = dyn_cast<RangePattern>(P)) {
      VisitStatement(Range->getLower());
      VisitStatement(Range->getUpper());
    } else if (const auto *Declaration = dyn_cast<DeclarationPattern>(P))
      VisitDeclaration(Declaration->getDeclaration());
    if (const auto *Alternative = dyn_cast<AlternativePattern>(P))
      if (const MatchPattern *Selector = Alternative->getSelector())
        Recurse(Selector, Recurse);
    if (const auto *Decomposition = dyn_cast<DecompositionPattern>(P);
        Instantiation && Decomposition) {
      for (const MatchPattern *Child :
           Instantiation->getDecompositionPatterns(Decomposition))
        Recurse(Child, Recurse);
    } else {
      for (const MatchPattern *Child : P->children())
        Recurse(Child, Recurse);
    }
  };
  VisitPattern(Pattern, VisitPattern);

  if (!Instantiation)
    return;
  for (const MatchPatternInfo &Info : Instantiation->infos()) {
    VisitStatement(Info.Condition);
    const MatchProjection *Projection = Info.Projection;
    if (!Projection)
      continue;
    VisitDeclaration(Projection->getHoldingVar());
    VisitDeclaration(Projection->getIntermediateVar());
    VisitDeclaration(Projection->getConditionVar());
    VisitDeclaration(Projection->getProjectedVar());
    VisitDeclaration(Projection->getDecomposedDecl());
    VisitStatement(Projection->getConditionExpr());
    VisitStatement(Projection->getProjectedExpr());
  }
}

void *MatchPattern::operator new(size_t bytes, const ASTContext &C,
                                 unsigned alignment) {
  return ::operator new(bytes, C, alignment);
}

const char *MatchPattern::getMatchPatternClassName() const {
  switch (Class) {
  case WildcardPatternClass:
    return "WildcardPattern";
  case ExpressionPatternClass:
    return "ExpressionPattern";
  case RangePatternClass:
    return "RangePattern";
  case ParenPatternClass:
    return "ParenPattern";
  case DeclarationPatternClass:
    return "DeclarationPattern";
  case TypePatternClass:
    return "TypePattern";
  case AndPatternClass:
    return "AndPattern";
  case OrPatternClass:
    return "OrPattern";
  case AlternativePatternClass:
    return "AlternativePattern";
  case DecompositionPatternClass:
    return "DecompositionPattern";
  }
  llvm_unreachable("unknown match pattern kind");
}

SourceLocation MatchPattern::getBeginLoc() const {
  switch (Class) {
  case WildcardPatternClass:
    return static_cast<const WildcardPattern *>(this)->getBeginLoc();
  case ExpressionPatternClass:
    return static_cast<const ExpressionPattern *>(this)->getBeginLoc();
  case RangePatternClass:
    return static_cast<const RangePattern *>(this)->getBeginLoc();
  case ParenPatternClass:
    return static_cast<const ParenPattern *>(this)->getBeginLoc();
  case DeclarationPatternClass:
    return static_cast<const DeclarationPattern *>(this)->getBeginLoc();
  case TypePatternClass:
    return static_cast<const TypePattern *>(this)->getBeginLoc();
  case AndPatternClass:
    return static_cast<const AndPattern *>(this)->getBeginLoc();
  case OrPatternClass:
    return static_cast<const OrPattern *>(this)->getBeginLoc();
  case AlternativePatternClass:
    return static_cast<const AlternativePattern *>(this)->getBeginLoc();
  case DecompositionPatternClass:
    return static_cast<const DecompositionPattern *>(this)->getBeginLoc();
  }
  llvm_unreachable("unknown match pattern kind");
}

SourceLocation MatchPattern::getEndLoc() const {
  switch (Class) {
  case WildcardPatternClass:
    return static_cast<const WildcardPattern *>(this)->getEndLoc();
  case ExpressionPatternClass:
    return static_cast<const ExpressionPattern *>(this)->getEndLoc();
  case RangePatternClass:
    return static_cast<const RangePattern *>(this)->getEndLoc();
  case ParenPatternClass:
    return static_cast<const ParenPattern *>(this)->getEndLoc();
  case DeclarationPatternClass:
    return static_cast<const DeclarationPattern *>(this)->getEndLoc();
  case TypePatternClass:
    return static_cast<const TypePattern *>(this)->getEndLoc();
  case AndPatternClass:
    return static_cast<const AndPattern *>(this)->getEndLoc();
  case OrPatternClass:
    return static_cast<const OrPattern *>(this)->getEndLoc();
  case AlternativePatternClass:
    return static_cast<const AlternativePattern *>(this)->getEndLoc();
  case DecompositionPatternClass:
    return static_cast<const DecompositionPattern *>(this)->getEndLoc();
  }
  llvm_unreachable("unknown match pattern kind");
}

llvm::iterator_range<MatchPattern **> MatchPattern::children() {
  switch (Class) {
  case WildcardPatternClass:
    return static_cast<WildcardPattern *>(this)->children();
  case ExpressionPatternClass:
    return static_cast<ExpressionPattern *>(this)->children();
  case RangePatternClass:
    return static_cast<RangePattern *>(this)->children();
  case ParenPatternClass:
    return static_cast<ParenPattern *>(this)->children();
  case DeclarationPatternClass:
    return static_cast<DeclarationPattern *>(this)->children();
  case TypePatternClass:
    return static_cast<TypePattern *>(this)->children();
  case AndPatternClass:
    return static_cast<AndPattern *>(this)->children();
  case OrPatternClass:
    return static_cast<OrPattern *>(this)->children();
  case AlternativePatternClass:
    return static_cast<AlternativePattern *>(this)->children();
  case DecompositionPatternClass:
    return static_cast<DecompositionPattern *>(this)->children();
  }
  llvm_unreachable("unknown match pattern kind");
}

ExpressionPattern::ExpressionPattern(Expr *E, bool IsPackExpansion)
    : MatchPattern(ExpressionPatternClass), E(E),
      IsPackExpansion(IsPackExpansion) {
  setDependence(E->getDependence());
}

SourceLocation ExpressionPattern::getBeginLoc() const {
  return E->getBeginLoc();
}

SourceLocation ExpressionPattern::getEndLoc() const {
  return E->getEndLoc();
}

RangePattern::RangePattern(Expr *Lower, SourceLocation EllipsisLoc, Expr *Upper)
    : MatchPattern(RangePatternClass), Lower(Lower), Upper(Upper),
      EllipsisLoc(EllipsisLoc) {
  setDependence(Lower->getDependence() | Upper->getDependence());
}

SourceLocation RangePattern::getBeginLoc() const {
  return Lower->getBeginLoc();
}

SourceLocation RangePattern::getEndLoc() const { return Upper->getEndLoc(); }

DeclarationPattern::DeclarationPattern(VarDecl *Declaration,
                                       SourceRange WrittenRange,
                                       VarDecl *PackSourceDeclaration)
    : MatchPattern(DeclarationPatternClass), Declaration(Declaration),
      PackSourceDeclaration(PackSourceDeclaration ? PackSourceDeclaration
                                                  : Declaration),
      DeclarationRange(WrittenRange) {
  setDependence(toExprDependenceForImpliedType(
      Declaration->getType()->getDependence()));
}

AlternativePattern::AlternativePattern(SourceRange Braces,
                                       SourceRange ConstraintRange,
                                       ConceptReference *Constraint,
                                       SourceLocation ColonLoc,
                                       MatchPattern *Pattern)
    : MatchPattern(AlternativePatternClass), Kind(TypeConstraint),
      DiscriminatorRange(ConstraintRange), Braces(Braces),
      Constraint(Constraint), ColonLoc(ColonLoc), Pattern(Pattern) {
  ExprDependence Dependence = computeDependence();
  if (const ASTTemplateArgumentListInfo *Args =
          Constraint->getTemplateArgsAsWritten())
    for (const TemplateArgumentLoc &Arg : Args->arguments())
      Dependence |= toExprDependence(Arg.getArgument().getDependence());
  setDependence(Dependence);
}

SourceLocation DeclarationPattern::getBeginLoc() const {
  return DeclarationRange.getBegin();
}

SourceLocation DeclarationPattern::getEndLoc() const {
  return DeclarationRange.getEnd();
}

DecompositionPattern::DecompositionPattern(ArrayRef<MatchPattern *> Patterns,
                                           SourceRange Squares)
    : MatchPattern(DecompositionPatternClass), NumPatterns(Patterns.size()),
      Squares(Squares) {
  std::uninitialized_copy(Patterns.begin(), Patterns.end(), getPatterns());
  setDependence(computeDependence());
}

DecompositionPattern *
DecompositionPattern::Create(const ASTContext &Ctx,
                             ArrayRef<MatchPattern *> Patterns,
                             SourceRange Squares) {
  void *Mem = Ctx.Allocate(totalSizeToAlloc<MatchPattern *>(Patterns.size()));
  return new (Mem) DecompositionPattern(Patterns, Squares);
}

DecompositionPattern *DecompositionPattern::CreateEmpty(const ASTContext &Ctx,
                                                        unsigned NumPatterns) {
  void *Mem = Ctx.Allocate(totalSizeToAlloc<MatchPattern *>(NumPatterns));
  return new (Mem) DecompositionPattern(NumPatterns);
}
