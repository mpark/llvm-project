//===- MatchPattern.h - Classes for representing C++ patterns ---*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file defines the C++ pattern AST node classes.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_AST_PATTERN_H
#define LLVM_CLANG_AST_PATTERN_H

#include "clang/AST/ASTConcept.h"
#include "clang/AST/DependenceFlags.h"
#include "clang/AST/Type.h"
#include "clang/Basic/SourceLocation.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/TrailingObjects.h"

namespace clang {

class ASTContext;
class Decl;
class Expr;
class Stmt;
class BindingDecl;
class DecompositionDecl;
class ValueDecl;
class VarDecl;
class BinaryOperator;

class MatchProjection {
public:
  enum ProjectionKind {
    AlternativeProjection,
    CastProjection,
    DecompositionProjection,
    RangeDecompositionProjection,
    RangeElementProjection,
  };
  enum class ValueSource { Subject, Intermediate };

private:
  ProjectionKind Kind;
  VarDecl *HoldingVar = nullptr;
  VarDecl *IntermediateVar = nullptr;
  VarDecl *ConditionVar = nullptr;
  VarDecl *ProjectedVar = nullptr;
  DecompositionDecl *DecomposedDecl = nullptr;
  Expr *ConditionExpr = nullptr;
  Expr *IntermediateExpr = nullptr;
  Expr *ProjectedExpr = nullptr;
  ValueSource ProjectedValueSource = ValueSource::Subject;
  bool ContiguousRange = false;

public:
  explicit MatchProjection(ProjectionKind Kind) : Kind(Kind) {}

  void *operator new(size_t Bytes, const ASTContext &Context,
                     unsigned Alignment = 8);
  void operator delete(void *, const ASTContext &, unsigned) noexcept {}

  ProjectionKind getKind() const { return Kind; }

  bool isContiguousRange() const { return ContiguousRange; }
  void setContiguousRange(bool Value) { ContiguousRange = Value; }

  VarDecl *getHoldingVar() const { return HoldingVar; }
  void setHoldingVar(VarDecl *D) { HoldingVar = D; }

  VarDecl *getIntermediateVar() const { return IntermediateVar; }
  void setIntermediateVar(VarDecl *D) { IntermediateVar = D; }

  VarDecl *getConditionVar() const { return ConditionVar; }
  void setConditionVar(VarDecl *D) { ConditionVar = D; }

  VarDecl *getProjectedVar() const { return ProjectedVar; }
  void setProjectedVar(VarDecl *D) { ProjectedVar = D; }

  DecompositionDecl *getDecomposedDecl() const { return DecomposedDecl; }
  void setDecomposedDecl(DecompositionDecl *D) { DecomposedDecl = D; }

  Expr *getConditionExpr() const { return ConditionExpr; }
  void setConditionExpr(Expr *E) { ConditionExpr = E; }

  Expr *getIntermediateExpr() const { return IntermediateExpr; }
  void setIntermediateExpr(Expr *E) { IntermediateExpr = E; }

  Expr *getProjectedExpr() const { return ProjectedExpr; }
  ValueSource getValueSource() const { return ProjectedValueSource; }
  void setProjectedExpr(Expr *E, ValueSource Source = ValueSource::Subject) {
    ProjectedExpr = E;
    ProjectedValueSource = Source;
  }
};

class MatchPattern {
public:
  enum MatchPatternClass {
    WildcardPatternClass,
    ExpressionPatternClass,
    RangePatternClass,
    ParenPatternClass,
    DeclarationPatternClass,
    TypePatternClass,
    AndPatternClass,
    OrPatternClass,
    AlternativePatternClass,
    DecompositionPatternClass,
  };

protected:
  // Make vanilla 'new' and 'delete' illegal for Stmts.
  void *operator new(size_t bytes) noexcept {
    llvm_unreachable("MatchPatterns cannot be allocated with regular 'new'.");
  }

  void operator delete(void *data) noexcept {
    llvm_unreachable("MatchPatterns cannot be released with regular 'delete'.");
  }

private:
  MatchPatternClass Class;
  ExprDependence Dependent;

public:
  // Only allow allocation of Stmts using the allocator in ASTContext
  // or by doing a placement new.
  void *operator new(size_t bytes, const ASTContext &C, unsigned alignment = 8);

  void *operator new(size_t bytes, const ASTContext *C,
                     unsigned alignment = 8) {
    return operator new(bytes, *C, alignment);
  }

  void *operator new(size_t bytes, void *mem) noexcept { return mem; }

  void operator delete(void *, const ASTContext &, unsigned) noexcept {}
  void operator delete(void *, const ASTContext *, unsigned) noexcept {}
  void operator delete(void *, size_t) noexcept {}
  void operator delete(void *, void *) noexcept {}

protected:
  explicit MatchPattern(MatchPatternClass MPC) : Class(MPC) {}

  void setDependence(ExprDependence D) { Dependent = D; }
public:
  MatchPatternClass getMatchPatternClass() const { return Class; }

  const char *getMatchPatternClassName() const;
  MatchPattern *IgnoreParens();
  const MatchPattern *IgnoreParens() const;

  /// Whether this pattern's written form requires a template region.
  bool requiresTemplateRegion() const;

  ExprDependence computeDependence() {
    ExprDependence Dependent = ExprDependence::None;
    for (const MatchPattern* C : children()) {
      Dependent |= C->getDependence();
    }
    return Dependent;
  }

  ExprDependence getDependence() const {
    return Dependent;
  }

  SourceRange getSourceRange() const LLVM_READONLY {
    return {getBeginLoc(), getEndLoc()};
  }

  SourceLocation getBeginLoc() const;
  SourceLocation getEndLoc() const;

  llvm::iterator_range<MatchPattern **> children();

  llvm::iterator_range<const MatchPattern *const *> children() const {
    return const_cast<MatchPattern *>(this)->children();
  }
};

class WildcardPattern final : public MatchPattern {
  SourceLocation Loc;
  bool IsPackExpansion;

public:
  explicit WildcardPattern(SourceLocation Loc, bool IsPackExpansion = false)
      : MatchPattern(WildcardPatternClass), Loc(Loc),
        IsPackExpansion(IsPackExpansion) {
    setDependence(ExprDependence::None);
  }

  static bool classof(const MatchPattern *P) {
    return P->getMatchPatternClass() == WildcardPatternClass;
  }

  bool isPackExpansion() const { return IsPackExpansion; }

  SourceLocation getBeginLoc() const { return Loc; }
  SourceLocation getEndLoc() const { return Loc; }

  llvm::iterator_range<MatchPattern **> children() {
    return {nullptr, nullptr};
  }

  llvm::iterator_range<const MatchPattern *const *> children() const {
    return const_cast<WildcardPattern *>(this)->children();
  }
};

class ExpressionPattern final : public MatchPattern {
  Expr *E;
  bool IsPackExpansion;

public:
  explicit ExpressionPattern(Expr *E, bool IsPackExpansion);

  static bool classof(const MatchPattern *P) {
    return P->getMatchPatternClass() == ExpressionPatternClass;
  }

  bool isPackExpansion() const { return IsPackExpansion; };

  SourceLocation getBeginLoc() const;
  SourceLocation getEndLoc() const;

  const Expr *getExpr() const { return E; }
  Expr *getExpr() { return E; }

  llvm::iterator_range<MatchPattern **> children() {
    return {nullptr, nullptr};
  }

  llvm::iterator_range<const MatchPattern *const *> children() const {
    return const_cast<ExpressionPattern *>(this)->children();
  }
};

class RangePattern final : public MatchPattern {
  Expr *Lower;
  Expr *Upper;
  SourceLocation EllipsisLoc;

public:
  RangePattern(Expr *Lower, SourceLocation EllipsisLoc, Expr *Upper);

  static bool classof(const MatchPattern *P) {
    return P->getMatchPatternClass() == RangePatternClass;
  }

  const Expr *getLower() const { return Lower; }
  Expr *getLower() { return Lower; }
  const Expr *getUpper() const { return Upper; }
  Expr *getUpper() { return Upper; }
  SourceLocation getEllipsisLoc() const { return EllipsisLoc; }
  SourceLocation getBeginLoc() const;
  SourceLocation getEndLoc() const;

  llvm::iterator_range<MatchPattern **> children() {
    return {nullptr, nullptr};
  }

  llvm::iterator_range<const MatchPattern *const *> children() const {
    return const_cast<RangePattern *>(this)->children();
  }
};

class ParenPattern final : public MatchPattern {
  SourceRange Parens;
  MatchPattern *Pattern;

public:
  explicit ParenPattern(SourceRange Parens, MatchPattern *Pattern)
      : MatchPattern(ParenPatternClass), Parens(Parens), Pattern(Pattern) {
    setDependence(computeDependence());
  }

  static bool classof(const MatchPattern *P) {
    return P->getMatchPatternClass() == ParenPatternClass;
  }

  SourceLocation getBeginLoc() const { return Parens.getBegin(); }
  SourceLocation getEndLoc() const { return Parens.getEnd(); }
  SourceRange getParens() const { return Parens; }

  const MatchPattern *getSubPattern() const { return Pattern; }
  MatchPattern *getSubPattern() { return Pattern; }

  llvm::iterator_range<MatchPattern **> children() {
    return {&Pattern, &Pattern + 1};
  }

  llvm::iterator_range<const MatchPattern *const *> children() const {
    return const_cast<ParenPattern *>(this)->children();
  }
};

class DeclarationPattern final : public MatchPattern {
  VarDecl *Declaration;
  VarDecl *PackSourceDeclaration;
  SourceRange DeclarationRange;

public:
  explicit DeclarationPattern(VarDecl *Declaration, SourceRange WrittenRange,
                              VarDecl *PackSourceDeclaration = nullptr);

  static bool classof(const MatchPattern *P) {
    return P->getMatchPatternClass() == DeclarationPatternClass;
  }

  const VarDecl *getDeclaration() const { return Declaration; }
  VarDecl *getDeclaration() { return Declaration; }
  VarDecl *getPackSourceDeclaration() const { return PackSourceDeclaration; }

  SourceLocation getBeginLoc() const;
  SourceLocation getEndLoc() const;

  llvm::iterator_range<MatchPattern **> children() {
    return {nullptr, nullptr};
  }

  llvm::iterator_range<const MatchPattern *const *> children() const {
    return const_cast<DeclarationPattern *>(this)->children();
  }
};

class TypePattern final : public MatchPattern {
  TypeSourceInfo *TInfo;

public:
  explicit TypePattern(TypeSourceInfo *TInfo)
      : MatchPattern(TypePatternClass), TInfo(TInfo) {
    setDependence(
        toExprDependenceForImpliedType(TInfo->getType()->getDependence()));
  }

  static bool classof(const MatchPattern *P) {
    return P->getMatchPatternClass() == TypePatternClass;
  }

  TypeSourceInfo *getTypeSourceInfo() const { return TInfo; }
  QualType getType() const { return TInfo->getType(); }

  SourceLocation getBeginLoc() const {
    return TInfo->getTypeLoc().getBeginLoc();
  }
  SourceLocation getEndLoc() const { return TInfo->getTypeLoc().getEndLoc(); }

  llvm::iterator_range<MatchPattern **> children() {
    return {nullptr, nullptr};
  }

  llvm::iterator_range<const MatchPattern *const *> children() const {
    return const_cast<TypePattern *>(this)->children();
  }
};

class OrPattern final : public MatchPattern {
  MutableArrayRef<MatchPattern *> Alternatives;
  ArrayRef<SourceLocation> OrLocs;
  ArrayRef<VarDecl *> Bindings;

public:
  explicit OrPattern(MutableArrayRef<MatchPattern *> Alternatives,
                     ArrayRef<SourceLocation> OrLocs,
                     ArrayRef<VarDecl *> Bindings)
      : MatchPattern(OrPatternClass), Alternatives(Alternatives),
        OrLocs(OrLocs), Bindings(Bindings) {
    assert(Alternatives.size() >= 2 &&
           OrLocs.size() + 1 == Alternatives.size());
    setDependence(computeDependence());
  }

  static bool classof(const MatchPattern *P) {
    return P->getMatchPatternClass() == OrPatternClass;
  }

  ArrayRef<MatchPattern *> alternatives() const { return Alternatives; }
  ArrayRef<SourceLocation> orLocations() const { return OrLocs; }
  ArrayRef<VarDecl *> bindings() const { return Bindings; }
  bool hasCommonBindingTypes() const;

  SourceLocation getBeginLoc() const {
    return Alternatives.front()->getBeginLoc();
  }
  SourceLocation getEndLoc() const { return Alternatives.back()->getEndLoc(); }

  llvm::iterator_range<MatchPattern **> children() {
    return {Alternatives.begin(), Alternatives.end()};
  }

  llvm::iterator_range<const MatchPattern *const *> children() const {
    return const_cast<OrPattern *>(this)->children();
  }
};

class AndPattern final : public MatchPattern {
  MutableArrayRef<MatchPattern *> Conjuncts;
  ArrayRef<SourceLocation> AndLocs;

public:
  explicit AndPattern(MutableArrayRef<MatchPattern *> Conjuncts,
                      ArrayRef<SourceLocation> AndLocs)
      : MatchPattern(AndPatternClass), Conjuncts(Conjuncts), AndLocs(AndLocs) {
    assert(Conjuncts.size() >= 2 && AndLocs.size() + 1 == Conjuncts.size());
    setDependence(computeDependence());
  }

  static bool classof(const MatchPattern *P) {
    return P->getMatchPatternClass() == AndPatternClass;
  }

  ArrayRef<MatchPattern *> conjuncts() const { return Conjuncts; }
  ArrayRef<SourceLocation> andLocations() const { return AndLocs; }

  SourceLocation getBeginLoc() const {
    return Conjuncts.front()->getBeginLoc();
  }
  SourceLocation getEndLoc() const { return Conjuncts.back()->getEndLoc(); }

  llvm::iterator_range<MatchPattern **> children() {
    return {Conjuncts.begin(), Conjuncts.end()};
  }

  llvm::iterator_range<const MatchPattern *const *> children() const {
    return const_cast<AndPattern *>(this)->children();
  }
};

class AlternativePattern final : public MatchPattern {
public:
  enum AlternativeKind {
    Generic,
    Named,
    ParameterizedName,
    Type,
    TypeConstraint,
    Empty
  };

private:
  AlternativeKind Kind;
  SourceRange DiscriminatorRange;
  SourceRange Braces;

  IdentifierInfo *Name = nullptr;
  MatchPattern *Selector = nullptr;
  ConceptReference *Constraint = nullptr;

  SourceLocation ColonLoc;
  MatchPattern *Pattern = nullptr;

public:
  static bool classof(const MatchPattern *P) {
    return P->getMatchPatternClass() == AlternativePatternClass;
  }

  explicit AlternativePattern(SourceRange Braces, MatchPattern *Pattern)
      : MatchPattern(AlternativePatternClass), Kind(Generic), Braces(Braces),
        Pattern(Pattern) {
    setDependence(computeDependence());
  }

  explicit AlternativePattern(SourceRange Braces, SourceRange NameRange,
                              IdentifierInfo *Name, SourceLocation ColonLoc,
                              MatchPattern *Pattern)
      : MatchPattern(AlternativePatternClass), Kind(Named),
        DiscriminatorRange(NameRange), Braces(Braces), Name(Name),
        ColonLoc(ColonLoc), Pattern(Pattern) {
    setDependence(computeDependence());
  }

  explicit AlternativePattern(SourceRange Braces, SourceRange NameRange,
                              IdentifierInfo *Name, MatchPattern *Argument,
                              SourceLocation ColonLoc, MatchPattern *Pattern)
      : MatchPattern(AlternativePatternClass), Kind(ParameterizedName),
        DiscriminatorRange(NameRange), Braces(Braces), Name(Name),
        Selector(Argument), ColonLoc(ColonLoc), Pattern(Pattern) {
    assert(isa<ExpressionPattern>(Argument) &&
           "parameterized alternative name requires an expression argument");
    setDependence(computeDependence() | Argument->getDependence());
  }

  explicit AlternativePattern(SourceRange Braces, MatchPattern *Selector,
                              SourceLocation ColonLoc, MatchPattern *Pattern)
      : MatchPattern(AlternativePatternClass), Kind(Type),
        DiscriminatorRange(Selector->getSourceRange()), Braces(Braces),
        Selector(Selector), ColonLoc(ColonLoc), Pattern(Pattern) {
    assert(isa<TypePattern>(Selector) &&
           "selected alternative pattern requires a type selector");
    setDependence(computeDependence() | Selector->getDependence());
  }

  explicit AlternativePattern(SourceRange Braces, SourceRange ConstraintRange,
                              ConceptReference *Constraint,
                              SourceLocation ColonLoc, MatchPattern *Pattern);

  explicit AlternativePattern(SourceRange Braces)
      : MatchPattern(AlternativePatternClass), Kind(Empty), Braces(Braces) {
    setDependence(ExprDependence::None);
  }

  AlternativeKind getAlternativeKind() const { return Kind; }
  bool isNamed() const { return Kind == Named; }
  bool isParameterizedNamed() const { return Kind == ParameterizedName; }
  bool isTypeSelected() const { return Kind == Type; }
  bool isTypeConstraintSelected() const { return Kind == TypeConstraint; }
  bool isSelected() const {
    return isParameterizedNamed() || isTypeSelected() ||
           isTypeConstraintSelected();
  }
  bool isEmpty() const { return Kind == Empty; }

  SourceRange getDiscriminatorRange() const { return DiscriminatorRange; }
  SourceRange getBraces() const { return Braces; }
  IdentifierInfo *getName() const { return Name; }
  const MatchPattern *getSelector() const { return Selector; }
  MatchPattern *getSelector() { return Selector; }
  const ConceptReference *getTypeConstraintSelector() const {
    return Constraint;
  }
  ConceptReference *getTypeConstraintSelector() { return Constraint; }
  const TypePattern *getTypeSelector() const {
    return isTypeSelected() ? static_cast<const TypePattern *>(Selector)
                            : nullptr;
  }
  TypePattern *getTypeSelector() {
    return isTypeSelected() ? static_cast<TypePattern *>(Selector) : nullptr;
  }
  const ExpressionPattern *getParameterizedNameArgument() const {
    return isParameterizedNamed()
               ? static_cast<const ExpressionPattern *>(Selector)
               : nullptr;
  }
  ExpressionPattern *getParameterizedNameArgument() {
    return isParameterizedNamed() ? static_cast<ExpressionPattern *>(Selector)
                                  : nullptr;
  }
  SourceLocation getColonLoc() const { return ColonLoc; }
  SourceLocation getBeginLoc() const { return Braces.getBegin(); }
  SourceLocation getEndLoc() const { return Braces.getEnd(); }

  const MatchPattern *getSubPattern() const { return Pattern; }
  MatchPattern *getSubPattern() { return Pattern; }

  llvm::iterator_range<MatchPattern **> children() {
    return {&Pattern, &Pattern + (Pattern != nullptr)};
  }

  llvm::iterator_range<const MatchPattern *const *> children() const {
    return const_cast<AlternativePattern *>(this)->children();
  }
};

class DecompositionPattern final
    : public MatchPattern,
      private llvm::TrailingObjects<DecompositionPattern, MatchPattern *> {
  friend class TrailingObjects;

  unsigned NumPatterns;
  SourceRange Squares;
  explicit DecompositionPattern(ArrayRef<MatchPattern *> Patterns,
                                SourceRange Squares);

  explicit DecompositionPattern(unsigned NumPatterns)
      : MatchPattern(DecompositionPatternClass), NumPatterns(NumPatterns) {}

  const MatchPattern *const *getPatterns() const {
    return getTrailingObjects();
  }

  MatchPattern **getPatterns() { return getTrailingObjects(); }

public:
  static bool classof(const MatchPattern *P) {
    return P->getMatchPatternClass() == DecompositionPatternClass;
  }

  unsigned numTrailingObjects(OverloadToken<MatchPattern *>) const {
    return NumPatterns;
  }

  static DecompositionPattern *Create(const ASTContext &Ctx,
                                      ArrayRef<MatchPattern *> Patterns,
                                      SourceRange Squares);

  static DecompositionPattern *CreateEmpty(const ASTContext &Ctx,
                                           unsigned NumPatterns);

  unsigned getNumPatterns() const { return NumPatterns; }

  ArrayRef<MatchPattern *> patterns() { return {getPatterns(), NumPatterns}; }
  ArrayRef<MatchPattern *> patterns() const {
    return {const_cast<MatchPattern **>(getPatterns()), NumPatterns};
  }

  SourceLocation getBeginLoc() const { return Squares.getBegin(); }
  SourceLocation getEndLoc() const { return Squares.getEnd(); }
  SourceRange getSquares() const { return Squares; }

  llvm::iterator_range<MatchPattern **> children() {
    return {getPatterns(), getPatterns() + NumPatterns};
  }

  llvm::iterator_range<const MatchPattern *const *> children() const {
    return const_cast<DecompositionPattern *>(this)->children();
  }
};

/// One state advertised by a closed alternative protocol. Only typed states
/// are projectable; an untyped state can advertise a value or be empty.
struct MatchAlternativeState {
  QualType Type;
  Expr *Value = nullptr;
  bool IsEmpty = false;
  // Original declaration for diagnostic spelling.
  const ValueDecl *ValueDeclaration = nullptr;

  bool isProjectable() const { return !Type.isNull(); }
};

/// The advertised states do not depend on the subject's cv/ref category.
struct MatchAlternativeDomain {
  QualType TraitsType;
  ArrayRef<MatchAlternativeState> States;
  bool IsExhaustive = true;
};

/// Checked index/get signatures for one subject type and value category.
struct MatchAlternativeProjectionInfo {
  const MatchAlternativeDomain *Domain;
  QualType IndexType;
  ArrayRef<QualType> Types;
  ArrayRef<ExprValueKind> ValueKinds;
  bool HasParameterizedIndexName = false;
};

enum class MatchPatternTestKind {
  None,
  StructuralEquality,
  Equality,
  Invocation,
  AlternativeDiscriminator
};

struct MatchIntegralPatternTest {
  const BinaryOperator *Comparison;
  llvm::APSInt Value;
};

struct MatchIntegralRangeTest {
  llvm::APSInt Lower;
  llvm::APSInt Upper;

  bool isEmpty() const { return llvm::APSInt::compareValues(Lower, Upper) > 0; }
  bool contains(const llvm::APSInt &Value) const {
    return llvm::APSInt::compareValues(Lower, Value) <= 0 &&
           llvm::APSInt::compareValues(Value, Upper) <= 0;
  }
};

/// Semantic state produced while checking one instantiation of a pattern.
///
/// MatchPattern nodes describe source syntax and can be shared by multiple
/// template or alternative instantiations. The expressions and declarations
/// used to execute a particular instantiation belong here instead.
struct MatchPatternInfo {
  MatchPattern *Pattern = nullptr;
  Expr *Condition = nullptr;
  MatchProjection *Projection = nullptr;
  MatchPatternTestKind TestKind = MatchPatternTestKind::None;
  const MatchIntegralPatternTest *IntegralTest = nullptr;
  const MatchIntegralRangeTest *IntegralRange = nullptr;
  const MatchAlternativeProjectionInfo *Alternatives = nullptr;
  ArrayRef<unsigned> SelectedAlternatives;
  ArrayRef<unsigned char> ViableOrAlternatives;
  ArrayRef<MatchPattern *> ExpandedPatterns;
  ArrayRef<MatchProjection *> RangeElements;
  QualType OpenAlternativeType;
  bool IsOpenAlternative = false;
  bool IsOpenAlternativeInitialization = false;
  bool TypePatternResolved = false;
  bool HasExpandedPatterns = false;
};

/// Map a shared guard or handler's declaration to the binding initialized by
/// one checked candidate.
struct MatchBindingAlias {
  ValueDecl *Declaration;
  ValueDecl *Value;
};

class MatchPatternInstantiation final
    : private llvm::TrailingObjects<MatchPatternInstantiation,
                                    MatchPatternInfo> {
  friend class llvm::TrailingObjects<MatchPatternInstantiation,
                                     MatchPatternInfo>;

  MatchPattern *Pattern;
  unsigned NumInfos;
  ArrayRef<MatchBindingAlias> BindingAliases;

  MatchPatternInstantiation(MatchPattern *Pattern, unsigned NumInfos)
      : Pattern(Pattern), NumInfos(NumInfos) {}

public:
  unsigned numTrailingObjects(OverloadToken<MatchPatternInfo>) const {
    return NumInfos;
  }

  static MatchPatternInstantiation *Create(const ASTContext &Ctx,
                                           MatchPattern *Pattern,
                                           ArrayRef<MatchPatternInfo> Infos);

  MatchPattern *getPattern() const { return Pattern; }
  ArrayRef<MatchPatternInfo> infos() const {
    return ArrayRef(getTrailingObjects(), NumInfos);
  }
  const MatchPatternInfo *find(const MatchPattern *P) const;
  ArrayRef<MatchPattern *>
  getDecompositionPatterns(const DecompositionPattern *P) const;
  bool isViableOrAlternative(const OrPattern *P, unsigned Index) const;
  ArrayRef<MatchBindingAlias> bindingAliases() const { return BindingAliases; }
  void setBindingAliases(const ASTContext &Ctx,
                         ArrayRef<MatchBindingAlias> Aliases);
  /// The declaration used by this candidate's guard and handler for Value.
  const ValueDecl *getBindingDeclaration(const ValueDecl *Value) const;
};

/// Visit immediate children in source order, stopping if the visitor returns
/// false. A checked pattern uses expanded decomposition elements and omits
/// non-viable or-pattern operands. This does not prescribe runtime test order.
bool traverseMatchPatternChildren(
    const MatchPattern *Pattern, const MatchPatternInstantiation *Instantiation,
    llvm::function_ref<bool(const MatchPattern *)> VisitChild);

/// Whether a pattern or any of its children satisfies the predicate.
bool anyMatchPattern(const MatchPattern *Pattern,
                     const MatchPatternInstantiation *Instantiation,
                     llvm::function_ref<bool(const MatchPattern *)> Predicate);

/// Visit the named bindings in source order. Without an instantiation,
/// or-patterns contribute their shared names rather than each operand's names.
void visitMatchPatternBindings(
    MatchPattern *Pattern, const MatchPatternInstantiation *Instantiation,
    llvm::function_ref<void(ValueDecl *)> VisitBinding);

/// Visit the declarations and statements that implement one semantically
/// checked pattern. Repeated pointers within the instantiation are reported
/// once.
void visitMatchPatternEvaluation(
    const MatchPattern *Pattern, const MatchPatternInstantiation *Instantiation,
    llvm::function_ref<void(const Decl *)> VisitDecl,
    llvm::function_ref<void(const Stmt *)> VisitStmt);

} // end namespace clang

#endif
