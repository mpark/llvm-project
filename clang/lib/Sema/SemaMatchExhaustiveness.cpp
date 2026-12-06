//===--- SemaMatchExhaustiveness.cpp - Pattern exhaustiveness checking ----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Implements a conservative usefulness check for C++ pattern matching.
///
//===----------------------------------------------------------------------===//

#include "clang/AST/ExprCXX.h"
#include "clang/AST/MatchPattern.h"
#include "clang/AST/TemplateBase.h"
#include "clang/AST/Type.h"
#include "clang/Sema/Sema.h"
#include "llvm/ADT/DenseMap.h"

#include <memory>
#include <optional>

using namespace clang;

namespace {

enum class Usefulness { NotUseful, MaybeUseful, Useful };
enum class ConstructorDomain { Required, RequiredAndResidual };

struct MatchWitnessContext {
  SourceLocation Loc;
  llvm::DenseMap<QualType, const MatchAlternativeDomain *> Domains;

  const MatchAlternativeDomain *getDomain(Sema &S, QualType Type) {
    Type = Type.getCanonicalType().getUnqualifiedType();
    auto [It, Inserted] = Domains.try_emplace(Type, nullptr);
    if (Inserted)
      It->second = S.LookupMatchAlternativeDomainForDiagnostic(Loc, Type);
    return It->second;
  }
};

struct CtorKey {
  enum Kind {
    Wildcard,
    Bool,
    Integer,
    IntegerRest,
    Enum,
    EnumRest,
    Product,
    Sequence,
    Alternative,
    AlternativeRest,
    OpenAlternative,
    OpenAlternativeRest,
    OpenAlternativeEmpty
  } K;
  bool BoolValue = false;
  llvm::APSInt IntegralValue;
  const EnumConstantDecl *Enumerator = nullptr;
  unsigned Arity = 0;
  SmallVector<QualType, 4> FieldTypes;
  QualType AlternativeOwnerType;
  unsigned AlternativeIndex = 0;
  const MatchAlternativeDomain *AlternativeDomain = nullptr;
  const MatchAlternativeProjectionInfo *Alternatives = nullptr;
  QualType OpenAlternativeType;
  bool IsOpenAlternativeInitialization = false;

  static CtorKey wildcardCtor() {
    CtorKey C;
    C.K = Wildcard;
    return C;
  }

  static CtorKey boolCtor(bool Value) {
    CtorKey C;
    C.K = Bool;
    C.BoolValue = Value;
    return C;
  }

  static CtorKey integerCtor(llvm::APSInt Value) {
    CtorKey C;
    C.K = Integer;
    C.IntegralValue = std::move(Value);
    return C;
  }

  static CtorKey integerRestCtor(llvm::APSInt Witness) {
    CtorKey C;
    C.K = IntegerRest;
    C.IntegralValue = std::move(Witness);
    return C;
  }

  static CtorKey enumCtor(llvm::APSInt Value,
                          const EnumConstantDecl *Enumerator = nullptr) {
    CtorKey C;
    C.K = Enum;
    C.IntegralValue = std::move(Value);
    C.Enumerator = Enumerator;
    return C;
  }

  static CtorKey enumRestCtor() {
    CtorKey C;
    C.K = EnumRest;
    return C;
  }

  static CtorKey productCtor(unsigned Arity,
                             ArrayRef<QualType> FieldTypes = {}) {
    CtorKey C;
    C.K = Product;
    C.Arity = Arity;
    C.FieldTypes.append(FieldTypes.begin(), FieldTypes.end());
    return C;
  }

  static CtorKey sequenceCtor(unsigned Arity,
                              ArrayRef<QualType> FieldTypes = {}) {
    CtorKey C = productCtor(Arity, FieldTypes);
    C.K = Sequence;
    return C;
  }

  static CtorKey
  alternativeCtor(const MatchAlternativeDomain *Domain, unsigned Index,
                  const MatchAlternativeProjectionInfo *Info = nullptr) {
    CtorKey C;
    C.K = Alternative;
    C.AlternativeOwnerType = Domain->TraitsType;
    C.AlternativeIndex = Index;
    C.AlternativeDomain = Domain;
    C.Alternatives = Info;
    return C;
  }

  static CtorKey alternativeCtor(const MatchAlternativeProjectionInfo *Info,
                                 unsigned Index) {
    return alternativeCtor(Info->Domain, Index, Info);
  }

  static CtorKey alternativeRestCtor(QualType OwnerType) {
    CtorKey C;
    C.K = AlternativeRest;
    C.AlternativeOwnerType = OwnerType;
    return C;
  }

  static CtorKey openAlternativeCtor(QualType OwnerType, QualType Type,
                                     bool IsInitialization = false) {
    CtorKey C;
    C.K = OpenAlternative;
    C.AlternativeOwnerType = OwnerType;
    C.OpenAlternativeType = Type;
    C.IsOpenAlternativeInitialization = IsInitialization;
    return C;
  }

  static CtorKey openAlternativeRestCtor(QualType OwnerType) {
    CtorKey C;
    C.K = OpenAlternativeRest;
    C.AlternativeOwnerType = OwnerType;
    return C;
  }

  static CtorKey openAlternativeEmptyCtor(QualType OwnerType) {
    CtorKey C;
    C.K = OpenAlternativeEmpty;
    C.AlternativeOwnerType = OwnerType;
    return C;
  }

  bool operator==(const CtorKey &Other) const {
    if (K != Other.K)
      return false;
    switch (K) {
    case Wildcard:
      return true;
    case Bool:
      return BoolValue == Other.BoolValue;
    case Integer:
      return IntegralValue == Other.IntegralValue;
    case IntegerRest:
      return true;
    case Enum:
      return IntegralValue == Other.IntegralValue;
    case EnumRest:
      return true;
    case Product:
    case Sequence:
      return Arity == Other.Arity;
    case Alternative:
      return AlternativeOwnerType.getCanonicalType() ==
                 Other.AlternativeOwnerType.getCanonicalType() &&
             AlternativeIndex == Other.AlternativeIndex;
    case AlternativeRest:
      return AlternativeOwnerType.getCanonicalType() ==
             Other.AlternativeOwnerType.getCanonicalType();
    case OpenAlternative:
      return AlternativeOwnerType.getCanonicalType() ==
                 Other.AlternativeOwnerType.getCanonicalType() &&
             OpenAlternativeType.getCanonicalType() ==
                 Other.OpenAlternativeType.getCanonicalType() &&
             IsOpenAlternativeInitialization ==
                 Other.IsOpenAlternativeInitialization;
    case OpenAlternativeRest:
    case OpenAlternativeEmpty:
      return AlternativeOwnerType.getCanonicalType() ==
             Other.AlternativeOwnerType.getCanonicalType();
    }
    llvm_unreachable("unhandled constructor kind");
  }
};

struct CoveragePattern {
  struct OrAlternative {
    const OrPattern *Pattern;
    unsigned Index;
    SourceLocation Loc;
  };

  enum Kind { Wild, Ctor, Range, Sequence, Opaque } K = Opaque;
  CtorKey C = CtorKey::productCtor(0);
  const MatchIntegralRangeTest *Interval = nullptr;
  SmallVector<std::shared_ptr<CoveragePattern>, 4> Fields;
  SmallVector<QualType, 4> FieldTypes;
  unsigned SequencePrefix = 0;
  SourceLocation Loc;
  SmallVector<OrAlternative, 2> OrAlternatives;

  static CoveragePattern wild(SourceLocation Loc = {}) {
    CoveragePattern P;
    P.K = Wild;
    P.Loc = Loc;
    return P;
  }

  static CoveragePattern opaque(SourceLocation Loc = {}) {
    CoveragePattern P;
    P.K = Opaque;
    P.Loc = Loc;
    return P;
  }

  static CoveragePattern ctor(CtorKey C, SourceLocation Loc = {}) {
    CoveragePattern P;
    P.K = Ctor;
    P.C = std::move(C);
    P.Loc = Loc;
    return P;
  }

  static CoveragePattern range(const MatchIntegralRangeTest *Interval,
                               SourceLocation Loc = {}) {
    CoveragePattern P;
    P.K = Range;
    P.Interval = Interval;
    P.Loc = Loc;
    return P;
  }
};

using PatternRow = SmallVector<CoveragePattern, 4>;
using TypeRow = SmallVector<QualType, 4>;
using CoveragePatterns = SmallVector<CoveragePattern, 4>;

struct IntegralValueDomain {
  llvm::APSInt Min;
  llvm::APSInt Max;

  bool contains(const llvm::APSInt &Value) const {
    return llvm::APSInt::compareValues(Min, Value) <= 0 &&
           llvm::APSInt::compareValues(Value, Max) <= 0;
  }
};

std::optional<llvm::APSInt> integralConstructorValue(const CtorKey &Ctor) {
  switch (Ctor.K) {
  case CtorKey::Bool:
    return llvm::APSInt(llvm::APInt(1, Ctor.BoolValue), true);
  case CtorKey::Integer:
  case CtorKey::Enum:
    return Ctor.IntegralValue;
  default:
    return std::nullopt;
  }
}

llvm::APSInt convertToIntegerLikeType(ASTContext &Ctx, llvm::APSInt V,
                                      QualType T) {
  T = T.getNonReferenceType().getUnqualifiedType();
  if (T->isBooleanType())
    return llvm::APSInt(llvm::APInt(1, !V.isZero()), true);

  QualType IntegerType =
      T->isEnumeralType() ? T->castAsEnumDecl()->getIntegerType() : T;
  unsigned Width = Ctx.getIntWidth(IntegerType);
  bool IsSigned = IntegerType->isSignedIntegerType();
  V = V.extOrTrunc(Width);
  V.setIsSigned(IsSigned);
  return V;
}

std::optional<IntegralValueDomain> integralValueDomain(ASTContext &Ctx,
                                                       QualType T) {
  T = T.getNonReferenceType().getUnqualifiedType();
  if (T->isBooleanType())
    return IntegralValueDomain{llvm::APSInt(llvm::APInt(1, 0), true),
                               llvm::APSInt(llvm::APInt(1, 1), true)};

  if (T->isIntegerType() && !T->isEnumeralType()) {
    unsigned Width = Ctx.getIntWidth(T);
    bool IsUnsigned = T->isUnsignedIntegerType();
    return IntegralValueDomain{llvm::APSInt::getMinValue(Width, IsUnsigned),
                               llvm::APSInt::getMaxValue(Width, IsUnsigned)};
  }

  if (!T->isEnumeralType())
    return std::nullopt;

  const EnumDecl *ED = T->castAsEnumDecl()->getDefinition();
  if (!ED || !ED->isCompleteDefinition())
    return std::nullopt;

  QualType IntegerType = ED->getIntegerType();
  unsigned Width = Ctx.getIntWidth(IntegerType);
  bool IsUnsigned = IntegerType->isUnsignedIntegerType();
  if (ED->isFixed())
    return IntegralValueDomain{llvm::APSInt::getMinValue(Width, IsUnsigned),
                               llvm::APSInt::getMaxValue(Width, IsUnsigned)};

  unsigned NumNegativeBits = ED->getNumNegativeBits();
  unsigned NumPositiveBits = ED->getNumPositiveBits();
  if (!NumNegativeBits) {
    llvm::APSInt Min(llvm::APInt::getZero(Width), IsUnsigned);
    llvm::APSInt Max(llvm::APInt::getLowBitsSet(Width, NumPositiveBits),
                     IsUnsigned);
    return IntegralValueDomain{std::move(Min), std::move(Max)};
  }

  unsigned NumBits = std::max(NumNegativeBits, NumPositiveBits + 1);
  llvm::APSInt Min(llvm::APInt::getSignedMinValue(NumBits).sextOrTrunc(Width),
                   false);
  llvm::APSInt Max(llvm::APInt::getSignedMaxValue(NumBits).sextOrTrunc(Width),
                   false);
  return IntegralValueDomain{std::move(Min), std::move(Max)};
}

const EnumConstantDecl *findEnumerator(ASTContext &Ctx, QualType T,
                                       llvm::APSInt &Value) {
  const EnumDecl *ED = T->castAsEnumDecl()->getDefinition();
  if (!ED)
    return nullptr;

  Value = convertToIntegerLikeType(Ctx, Value, T);
  for (const EnumConstantDecl *ECD : ED->enumerators()) {
    llvm::APSInt EnumValue = ECD->getInitVal();
    EnumValue = convertToIntegerLikeType(Ctx, EnumValue, T);
    if (EnumValue == Value)
      return ECD;
  }
  return nullptr;
}

std::optional<CoveragePatterns>
constantPatternsFor(Sema &S, const MatchIntegralPatternTest *Test,
                    QualType SubjectType, SourceLocation Loc) {
  if (!Test)
    return std::nullopt;
  const BinaryOperator *Comparison = Test->Comparison;

  SubjectType = SubjectType.getNonReferenceType().getUnqualifiedType();
  std::optional<IntegralValueDomain> Domain =
      integralValueDomain(S.Context, SubjectType);
  if (!Domain)
    return std::nullopt;

  // Reverse the conversions applied by built-in ==, then verify the candidate
  // by converting it forward again. This distinguishes an unsigned subject
  // compared with -1 from an unsigned char subject compared with 256.
  llvm::APSInt Compared = convertToIntegerLikeType(
      S.Context, Test->Value, Comparison->getRHS()->getType());
  llvm::APSInt Value =
      convertToIntegerLikeType(S.Context, Compared, SubjectType);
  llvm::APSInt ConvertedSubject = convertToIntegerLikeType(
      S.Context, Value, Comparison->getLHS()->getType());
  if (!Domain->contains(Value) || ConvertedSubject != Compared)
    return CoveragePatterns{};

  if (SubjectType->isBooleanType())
    return CoveragePatterns{
        CoveragePattern::ctor(CtorKey::boolCtor(!Value.isZero()), Loc)};

  if (SubjectType->isIntegerType() && !SubjectType->isEnumeralType())
    return CoveragePatterns{
        CoveragePattern::ctor(CtorKey::integerCtor(std::move(Value)), Loc)};

  if (SubjectType->isEnumeralType()) {
    const EnumConstantDecl *ECD = findEnumerator(S.Context, SubjectType, Value);
    return CoveragePatterns{
        CoveragePattern::ctor(CtorKey::enumCtor(std::move(Value), ECD), Loc)};
  }

  return std::nullopt;
}

CoveragePatterns makePatterns(Sema &S, MatchPattern *Pattern,
                              const MatchPatternInstantiation *Instantiation,
                              QualType Type) {
  Type = Type.getNonReferenceType().getUnqualifiedType();
  switch (Pattern->getMatchPatternClass()) {
  case MatchPattern::WildcardPatternClass:
    return {CoveragePattern::wild(Pattern->getBeginLoc())};

  case MatchPattern::DeclarationPatternClass: {
    auto *P = static_cast<DeclarationPattern *>(Pattern);
    const MatchPatternInfo *Info = Instantiation->find(P);
    if (Info && Info->Projection &&
        Info->Projection->getKind() == MatchProjection::CastProjection)
      return {CoveragePattern::opaque(Pattern->getBeginLoc())};
    return {CoveragePattern::wild(Pattern->getBeginLoc())};
  }

  case MatchPattern::TypePatternClass: {
    auto *P = static_cast<TypePattern *>(Pattern);
    const MatchPatternInfo *Info = Instantiation->find(P);
    if (!Info || !Info->TypePatternResolved)
      return {CoveragePattern::opaque(Pattern->getBeginLoc())};
    if (Info->Projection)
      return {CoveragePattern::opaque(Pattern->getBeginLoc())};
    return {CoveragePattern::wild(Pattern->getBeginLoc())};
  }

  case MatchPattern::ExpressionPatternClass: {
    auto *P = static_cast<ExpressionPattern *>(Pattern);
    const MatchPatternInfo *Info = Instantiation->find(P);
    if (Info &&
        Info->TestKind == MatchPatternTestKind::AlternativeDiscriminator) {
      CoveragePatterns Results;
      for (unsigned Index : Info->SelectedAlternatives)
        Results.push_back(CoveragePattern::ctor(
            CtorKey::alternativeCtor(Info->Alternatives, Index),
            P->getBeginLoc()));
      return Results;
    }
    if (auto Constants = constantPatternsFor(
            S, Info ? Info->IntegralTest : nullptr, Type, P->getBeginLoc()))
      return std::move(*Constants);
    return {CoveragePattern::opaque(Pattern->getBeginLoc())};
  }

  case MatchPattern::RangePatternClass: {
    const MatchPatternInfo *Info = Instantiation->find(Pattern);
    if (!Info || !Info->IntegralRange)
      return {CoveragePattern::opaque(Pattern->getBeginLoc())};
    return {
        CoveragePattern::range(Info->IntegralRange, Pattern->getBeginLoc())};
  }

  case MatchPattern::ParenPatternClass:
    return makePatterns(S,
                        static_cast<ParenPattern *>(Pattern)->getSubPattern(),
                        Instantiation, Type);

  case MatchPattern::AndPatternClass: {
    auto Intersect = [&](const CoveragePattern &LHS, const CoveragePattern &RHS,
                         auto &Recurse) -> CoveragePatterns {
      if (LHS.K == CoveragePattern::Wild)
        return {RHS};
      if (RHS.K == CoveragePattern::Wild)
        return {LHS};
      if (LHS.K == CoveragePattern::Opaque ||
          RHS.K == CoveragePattern::Opaque ||
          ((LHS.K == CoveragePattern::Sequence ||
            RHS.K == CoveragePattern::Sequence) &&
           (LHS.K != RHS.K || LHS.C.Arity != RHS.C.Arity ||
            LHS.SequencePrefix != RHS.SequencePrefix))) {
        CoveragePattern Result =
            CoveragePattern::opaque(LHS.Loc.isValid() ? LHS.Loc : RHS.Loc);
        llvm::append_range(Result.OrAlternatives, LHS.OrAlternatives);
        llvm::append_range(Result.OrAlternatives, RHS.OrAlternatives);
        return {std::move(Result)};
      }
      if (LHS.K == CoveragePattern::Range || RHS.K == CoveragePattern::Range) {
        const CoveragePattern &Range =
            LHS.K == CoveragePattern::Range ? LHS : RHS;
        const CoveragePattern &Other =
            LHS.K == CoveragePattern::Range ? RHS : LHS;
        CoveragePattern Result = Other;
        if (Other.K == CoveragePattern::Range) {
          llvm::APSInt Lower =
              llvm::APSInt::compareValues(Range.Interval->Lower,
                                          Other.Interval->Lower) > 0
                  ? Range.Interval->Lower
                  : Other.Interval->Lower;
          llvm::APSInt Upper =
              llvm::APSInt::compareValues(Range.Interval->Upper,
                                          Other.Interval->Upper) < 0
                  ? Range.Interval->Upper
                  : Other.Interval->Upper;
          if (llvm::APSInt::compareValues(Lower, Upper) > 0)
            return {};
          auto *Interval = new (S.Context)
              MatchIntegralRangeTest{std::move(Lower), std::move(Upper)};
          S.Context.addDestruction(Interval);
          Result.Interval = Interval;
        } else {
          auto Value = integralConstructorValue(Other.C);
          if (!Value || !Range.Interval->contains(*Value))
            return {};
        }
        llvm::append_range(Result.OrAlternatives, Range.OrAlternatives);
        return {std::move(Result)};
      }
      if (!(LHS.C == RHS.C))
        return {};

      CoveragePattern Initial = LHS;
      Initial.Fields.clear();
      Initial.FieldTypes.clear();
      llvm::append_range(Initial.OrAlternatives, RHS.OrAlternatives);
      CoveragePatterns Results = {std::move(Initial)};
      unsigned NumFields = std::max(LHS.Fields.size(), RHS.Fields.size());
      for (unsigned I = 0; I != NumFields; ++I) {
        CoveragePattern L = I < LHS.Fields.size()
                                ? *LHS.Fields[I]
                                : CoveragePattern::wild(LHS.Loc);
        CoveragePattern R = I < RHS.Fields.size()
                                ? *RHS.Fields[I]
                                : CoveragePattern::wild(RHS.Loc);
        CoveragePatterns Fields = Recurse(L, R, Recurse);
        CoveragePatterns Expanded;
        for (const CoveragePattern &Result : Results)
          for (const CoveragePattern &Field : Fields) {
            CoveragePattern Copy = Result;
            Copy.Fields.push_back(std::make_shared<CoveragePattern>(Field));
            QualType FieldType = I < LHS.FieldTypes.size()   ? LHS.FieldTypes[I]
                                 : I < RHS.FieldTypes.size() ? RHS.FieldTypes[I]
                                                             : QualType();
            Copy.FieldTypes.push_back(FieldType);
            Expanded.push_back(std::move(Copy));
          }
        Results = std::move(Expanded);
      }
      for (CoveragePattern &Result : Results)
        if (Result.C.K == CtorKey::Product || Result.C.K == CtorKey::Sequence)
          Result.C.FieldTypes = Result.FieldTypes;
      return Results;
    };

    auto *P = static_cast<AndPattern *>(Pattern);
    CoveragePatterns Results =
        makePatterns(S, P->conjuncts().front(), Instantiation, Type);
    for (MatchPattern *Conjunct : P->conjuncts().drop_front()) {
      CoveragePatterns RHS = makePatterns(S, Conjunct, Instantiation, Type);
      CoveragePatterns Expanded;
      for (const CoveragePattern &Left : Results)
        for (const CoveragePattern &Right : RHS)
          llvm::append_range(Expanded, Intersect(Left, Right, Intersect));
      Results = std::move(Expanded);
    }
    return Results;
  }

  case MatchPattern::OrPatternClass: {
    auto *P = static_cast<OrPattern *>(Pattern);
    CoveragePatterns Results;
    for (auto [I, Alternative] : llvm::enumerate(P->alternatives())) {
      if (!Instantiation->isViableOrAlternative(P, I))
        continue;
      CoveragePatterns ChildPatterns =
          makePatterns(S, Alternative, Instantiation, Type);
      for (CoveragePattern &Child : ChildPatterns) {
        Child.OrAlternatives.push_back(
            {P, static_cast<unsigned>(I), Alternative->getBeginLoc()});
        Results.push_back(std::move(Child));
      }
    }
    return Results;
  }

  case MatchPattern::DecompositionPatternClass: {
    auto *P = static_cast<DecompositionPattern *>(Pattern);
    ArrayRef<MatchPattern *> Patterns =
        Instantiation->getDecompositionPatterns(P);
    const MatchPatternInfo *Info = Instantiation->find(P);
    bool IsRange = Info && Info->Projection &&
                   Info->Projection->getKind() ==
                       MatchProjection::RangeDecompositionProjection;
    bool HasRest = IsRange && llvm::is_contained(Info->RangeElements, nullptr);
    CoveragePattern Initial = CoveragePattern::ctor(
        IsRange ? CtorKey::sequenceCtor(Patterns.size() - HasRest)
                : CtorKey::productCtor(Patterns.size()),
        P->getBeginLoc());
    if (HasRest) {
      Initial.K = CoveragePattern::Sequence;
      Initial.SequencePrefix = llvm::find(Info->RangeElements, nullptr) -
                               Info->RangeElements.begin();
    }
    CoveragePatterns Results = {std::move(Initial)};
    DecompositionDecl *DD = Info && Info->Projection
                                ? Info->Projection->getDecomposedDecl()
                                : nullptr;
    for (auto [I, Child] : llvm::enumerate(Patterns)) {
      if (IsRange && !Info->RangeElements[I])
        continue;
      QualType FieldType = S.Context.DependentTy;
      if (IsRange)
        FieldType = Info->RangeElements[I]->getProjectedExpr()->getType();
      else if (DD && I < DD->bindings().size())
        FieldType = DD->bindings()[I]->getBinding()->getType();
      CoveragePatterns Children =
          makePatterns(S, Child, Instantiation, FieldType);
      CoveragePatterns Expanded;
      for (const CoveragePattern &Result : Results) {
        for (const CoveragePattern &ChildPattern : Children) {
          CoveragePattern Copy = Result;
          Copy.FieldTypes.push_back(FieldType);
          Copy.Fields.push_back(
              std::make_shared<CoveragePattern>(ChildPattern));
          llvm::append_range(Copy.OrAlternatives, ChildPattern.OrAlternatives);
          Expanded.push_back(std::move(Copy));
        }
      }
      Results = std::move(Expanded);
    }
    for (CoveragePattern &Result : Results)
      Result.C.FieldTypes = Result.FieldTypes;
    return Results;
  }

  case MatchPattern::AlternativePatternClass: {
    auto *P = static_cast<AlternativePattern *>(Pattern);
    const MatchPatternInfo *Info = Instantiation->find(P);
    if (Info && Info->IsOpenAlternative) {
      if (P->isEmpty())
        return {CoveragePattern::ctor(CtorKey::openAlternativeEmptyCtor(Type),
                                      P->getBeginLoc())};
      if (Info->OpenAlternativeType.isNull())
        return {CoveragePattern::opaque(P->getBeginLoc())};

      CtorKey C =
          CtorKey::openAlternativeCtor(Type, Info->OpenAlternativeType,
                                       Info->IsOpenAlternativeInitialization);
      CoveragePattern Initial =
          CoveragePattern::ctor(std::move(C), P->getBeginLoc());
      CoveragePatterns Results;
      QualType FieldType = Info->OpenAlternativeType;
      if (Info->Projection && Info->Projection->getProjectedExpr())
        FieldType = Info->Projection->getProjectedExpr()->getType();
      for (CoveragePattern &Child :
           makePatterns(S, P->getSubPattern(), Instantiation, FieldType)) {
        CoveragePattern Result = Initial;
        Result.FieldTypes.push_back(FieldType);
        llvm::append_range(Result.OrAlternatives, Child.OrAlternatives);
        Result.Fields.push_back(
            std::make_shared<CoveragePattern>(std::move(Child)));
        Results.push_back(std::move(Result));
      }
      return Results;
    }
    if (!Info || Info->SelectedAlternatives.empty())
      return {CoveragePattern::opaque(Pattern->getBeginLoc())};

    CoveragePatterns Results;
    for (unsigned Index : Info->SelectedAlternatives) {
      CtorKey C = CtorKey::alternativeCtor(Info->Alternatives, Index);
      CoveragePattern Result =
          CoveragePattern::ctor(std::move(C), P->getBeginLoc());
      if (!Info->Alternatives->Domain->States[Index].isProjectable() ||
          !P->getSubPattern()) {
        Results.push_back(std::move(Result));
        continue;
      }

      QualType FieldType = Info->Alternatives->Types[Index];
      if (Info->Projection && Info->Projection->getProjectedExpr())
        FieldType = Info->Projection->getProjectedExpr()->getType();
      CoveragePatterns Children;
      if (const TypePattern *Selector = P->getTypeSelector()) {
        const MatchPatternInfo *SelectorInfo = Instantiation->find(Selector);
        if (!SelectorInfo || !SelectorInfo->TypePatternResolved)
          Children = {CoveragePattern::opaque(Selector->getBeginLoc())};
        else if (SelectorInfo->Projection)
          Children = {CoveragePattern::opaque(Selector->getBeginLoc())};
      }
      if (Children.empty())
        Children =
            makePatterns(S, P->getSubPattern(), Instantiation, FieldType);
      for (CoveragePattern &Child : Children) {
        CoveragePattern Copy = Result;
        Copy.FieldTypes.push_back(FieldType);
        llvm::append_range(Copy.OrAlternatives, Child.OrAlternatives);
        Copy.Fields.push_back(
            std::make_shared<CoveragePattern>(std::move(Child)));
        Results.push_back(std::move(Copy));
      }
    }
    return Results;
  }
  }
  llvm_unreachable("unhandled pattern kind");
}

CoveragePattern makeAlternativeDomainPattern(
    const MatchAlternativeProjectionInfo *Alternatives, unsigned Index,
    std::optional<CoveragePattern> Field, SourceLocation Loc) {
  CtorKey C = CtorKey::alternativeCtor(Alternatives, Index);
  CoveragePattern Result = CoveragePattern::ctor(std::move(C), Loc);
  if (Field && Alternatives->Domain->States[Index].isProjectable()) {
    Result.FieldTypes.push_back(Alternatives->Types[Index]);
    Result.Fields.push_back(
        std::make_shared<CoveragePattern>(std::move(*Field)));
  }
  return Result;
}

// Build an upper bound on the candidate's structural domain. Constraints away
// from the path to Candidate become wildcards, so an imprecise result can only
// retain an unnecessary specialization.
std::optional<CoveragePattern>
makeCandidateDomainPattern(MatchPattern *Pattern,
                           const Sema::MatchCandidateDomain &Domain) {
  const AlternativePattern *Candidate = Domain.Candidate;
  const Sema::MatchPatternState &State = Domain.PatternState;
  if (Pattern == Candidate) {
    std::optional<CoveragePattern> Field;
    if (Candidate->getSubPattern())
      Field = CoveragePattern::wild(Candidate->getSubPattern()->getBeginLoc());
    return makeAlternativeDomainPattern(Domain.Alternatives, Domain.Index,
                                        std::move(Field),
                                        Pattern->getBeginLoc());
  }

  switch (Pattern->getMatchPatternClass()) {
  case MatchPattern::ParenPatternClass:
    return makeCandidateDomainPattern(
        static_cast<ParenPattern *>(Pattern)->getSubPattern(), Domain);

  case MatchPattern::AndPatternClass:
  case MatchPattern::OrPatternClass:
    for (MatchPattern *Child : Pattern->children())
      if (std::optional<CoveragePattern> ChildDomain =
              makeCandidateDomainPattern(Child, Domain))
        return ChildDomain;
    break;

  case MatchPattern::AlternativePatternClass: {
    auto *Alternative = static_cast<AlternativePattern *>(Pattern);
    const MatchPatternInfo *Info = State.find(Alternative);
    if (!Info || Info->SelectedAlternatives.size() != 1 ||
        !Alternative->getSubPattern())
      break;
    std::optional<CoveragePattern> Field =
        makeCandidateDomainPattern(Alternative->getSubPattern(), Domain);
    if (!Field)
      break;
    return makeAlternativeDomainPattern(
        Info->Alternatives, Info->SelectedAlternatives.front(),
        std::move(*Field), Pattern->getBeginLoc());
  }

  case MatchPattern::DecompositionPatternClass: {
    auto *Decomposition = static_cast<DecompositionPattern *>(Pattern);
    const MatchPatternInfo *Info = State.find(Decomposition);
    if (!Info || !Info->Projection ||
        !Info->Projection->getDecomposedDecl())
      break;

    ArrayRef<MatchPattern *> Patterns =
        Info->HasExpandedPatterns ? Info->ExpandedPatterns
                                  : Decomposition->patterns();
    SmallVector<BindingDecl *, 4> Bindings;
    llvm::append_range(
        Bindings, Info->Projection->getDecomposedDecl()->flat_bindings());
    if (Bindings.size() != Patterns.size())
      break;

    std::optional<unsigned> CandidateField;
    std::optional<CoveragePattern> CandidateDomain;
    for (auto [I, Child] : llvm::enumerate(Patterns)) {
      CandidateDomain = makeCandidateDomainPattern(Child, Domain);
      if (CandidateDomain) {
        CandidateField = I;
        break;
      }
    }
    if (!CandidateField)
      break;

    CoveragePattern Result = CoveragePattern::ctor(
        CtorKey::productCtor(Patterns.size()), Pattern->getBeginLoc());
    for (auto [I, Child, Binding] : llvm::enumerate(Patterns, Bindings)) {
      QualType FieldType = Binding->getBinding()->getType();
      Result.FieldTypes.push_back(FieldType);
      CoveragePattern Field =
          I == *CandidateField
              ? std::move(*CandidateDomain)
              : CoveragePattern::wild(Child->getBeginLoc());
      Result.Fields.push_back(
          std::make_shared<CoveragePattern>(std::move(Field)));
    }
    Result.C.FieldTypes = Result.FieldTypes;
    return Result;
  }

  case MatchPattern::WildcardPatternClass:
  case MatchPattern::DeclarationPatternClass:
  case MatchPattern::TypePatternClass:
  case MatchPattern::ExpressionPatternClass:
  case MatchPattern::RangePatternClass:
    break;
  }
  return std::nullopt;
}

void appendCtorFields(const CoveragePattern &P, const CtorKey &C,
                      PatternRow &OutPatterns, TypeRow &OutTypes) {
  switch (C.K) {
  case CtorKey::Wildcard:
    llvm_unreachable("wildcard witnesses are not pattern constructors");
  case CtorKey::Bool:
  case CtorKey::Integer:
  case CtorKey::IntegerRest:
  case CtorKey::Enum:
  case CtorKey::EnumRest:
    return;
  case CtorKey::Product:
    for (unsigned I = 0; I < C.Arity; ++I) {
      if (P.K == CoveragePattern::Ctor && P.C == C && I < P.Fields.size()) {
        OutPatterns.push_back(*P.Fields[I]);
        OutTypes.push_back(P.FieldTypes[I]);
      } else {
        OutPatterns.push_back(CoveragePattern::wild(P.Loc));
        OutTypes.push_back(I < P.FieldTypes.size()   ? P.FieldTypes[I]
                           : I < C.FieldTypes.size() ? C.FieldTypes[I]
                                                     : QualType());
      }
    }
    return;
  case CtorKey::Sequence: {
    unsigned Suffix = P.Fields.size() - P.SequencePrefix;
    for (unsigned I = 0; I < C.Arity; ++I) {
      std::optional<unsigned> Field;
      if (P.K == CoveragePattern::Ctor && P.C == C)
        Field = I;
      else if (P.K == CoveragePattern::Sequence) {
        if (I < P.SequencePrefix)
          Field = I;
        else if (I >= C.Arity - Suffix)
          Field = P.SequencePrefix + I - (C.Arity - Suffix);
      }
      if (Field && *Field < P.Fields.size()) {
        OutPatterns.push_back(*P.Fields[*Field]);
        OutTypes.push_back(P.FieldTypes[*Field]);
      } else {
        OutPatterns.push_back(CoveragePattern::wild(P.Loc));
        OutTypes.push_back(C.FieldTypes.front());
      }
    }
    return;
  }
  case CtorKey::Alternative:
    if (!C.AlternativeDomain->States[C.AlternativeIndex].isProjectable())
      return;
    if (P.K == CoveragePattern::Ctor && P.C == C && !P.Fields.empty()) {
      OutPatterns.push_back(*P.Fields.front());
      OutTypes.push_back(P.FieldTypes.front());
    } else {
      OutPatterns.push_back(CoveragePattern::wild(P.Loc));
      OutTypes.push_back(
          C.Alternatives
              ? C.Alternatives->Types[C.AlternativeIndex]
              : C.AlternativeDomain->States[C.AlternativeIndex].Type);
    }
    return;
  case CtorKey::AlternativeRest:
    return;
  case CtorKey::OpenAlternative:
    if (P.K == CoveragePattern::Ctor && P.C == C && !P.Fields.empty()) {
      OutPatterns.push_back(*P.Fields.front());
      OutTypes.push_back(P.FieldTypes.front());
    } else {
      OutPatterns.push_back(CoveragePattern::wild(P.Loc));
      OutTypes.push_back(C.OpenAlternativeType);
    }
    return;
  case CtorKey::OpenAlternativeRest:
  case CtorKey::OpenAlternativeEmpty:
    return;
  }
  llvm_unreachable("unhandled constructor kind");
}

bool specializePattern(const CoveragePattern &P, const CtorKey &C,
                       PatternRow &OutPatterns, TypeRow &OutTypes) {
  switch (P.K) {
  case CoveragePattern::Opaque:
    return false;
  case CoveragePattern::Wild:
    appendCtorFields(P, C, OutPatterns, OutTypes);
    return true;
  case CoveragePattern::Ctor:
    if (!(P.C == C))
      return false;
    appendCtorFields(P, C, OutPatterns, OutTypes);
    return true;
  case CoveragePattern::Range: {
    auto Value = integralConstructorValue(C);
    return Value && P.Interval->contains(*Value);
  }
  case CoveragePattern::Sequence:
    if (C.K != CtorKey::Sequence || C.Arity < P.C.Arity)
      return false;
    appendCtorFields(P, C, OutPatterns, OutTypes);
    return true;
  }
  llvm_unreachable("unhandled coverage pattern kind");
}

std::optional<llvm::APSInt>
firstMissingValueInRange(const IntegralValueDomain &Domain,
                         ArrayRef<llvm::APSInt> SortedValues) {
  auto FindMissing =
      [&](llvm::APSInt Lower,
          const llvm::APSInt &Upper) -> std::optional<llvm::APSInt> {
    llvm::APSInt Expected = std::move(Lower);
    for (const llvm::APSInt &Value : SortedValues) {
      if (llvm::APSInt::compareValues(Value, Expected) < 0)
        continue;
      if (llvm::APSInt::compareValues(Value, Upper) > 0)
        break;
      if (Value != Expected)
        return Expected;
      if (Expected == Upper)
        return std::nullopt;
      ++Expected;
    }
    return Expected;
  };

  // Prefer a small nonnegative witness before looking through negative values.
  llvm::APSInt Zero(llvm::APInt::getZero(Domain.Min.getBitWidth()),
                    Domain.Min.isUnsigned());
  if (Domain.contains(Zero)) {
    if (std::optional<llvm::APSInt> Missing = FindMissing(Zero, Domain.Max))
      return Missing;
    if (Domain.Min != Zero) {
      llvm::APSInt MinusOne(llvm::APInt::getAllOnes(Domain.Min.getBitWidth()),
                            false);
      return FindMissing(Domain.Min, MinusOne);
    }
    return std::nullopt;
  }
  return FindMissing(Domain.Min, Domain.Max);
}

std::optional<SmallVector<llvm::APSInt, 4>>
rangePartitionValues(const IntegralValueDomain &Domain,
                     ArrayRef<PatternRow> Matrix,
                     const CoveragePattern &Candidate) {
  if (Candidate.K != CoveragePattern::Range &&
      llvm::none_of(Matrix, [](const PatternRow &Row) {
        return !Row.empty() && Row.front().K == CoveragePattern::Range;
      }))
    return std::nullopt;

  SmallVector<llvm::APSInt, 4> Boundaries = {Domain.Min};
  auto AddBoundary = [&](llvm::APSInt Value) {
    if (!Domain.contains(Value))
      return;
    Value = Value.extOrTrunc(Domain.Min.getBitWidth());
    Value.setIsUnsigned(Domain.Min.isUnsigned());
    Boundaries.push_back(std::move(Value));
  };
  auto AddAfter = [&](llvm::APSInt Value) {
    if (Domain.contains(Value) && Value != Domain.Max) {
      ++Value;
      AddBoundary(std::move(Value));
    }
  };
  auto AddPattern = [&](const CoveragePattern &Pattern) {
    if (Pattern.K == CoveragePattern::Range) {
      if (Pattern.Interval->isEmpty())
        return;
      AddBoundary(Pattern.Interval->Lower);
      AddAfter(Pattern.Interval->Upper);
    } else if (Pattern.K == CoveragePattern::Ctor) {
      if (auto Value = integralConstructorValue(Pattern.C)) {
        AddBoundary(*Value);
        AddAfter(*Value);
      }
    }
  };
  AddPattern(Candidate);
  for (const PatternRow &Row : Matrix)
    if (!Row.empty())
      AddPattern(Row.front());

  // Matching is constant between successive boundaries. One representative
  // from each interval suffices, regardless of how many integers it contains.
  llvm::APSInt Zero(llvm::APInt::getZero(Domain.Min.getBitWidth()),
                    Domain.Min.isUnsigned());
  AddBoundary(Zero);
  llvm::sort(Boundaries);
  Boundaries.erase(std::unique(Boundaries.begin(), Boundaries.end()),
                   Boundaries.end());
  if (Domain.contains(Zero))
    std::rotate(Boundaries.begin(), llvm::find(Boundaries, Zero),
                Boundaries.end());
  return Boundaries;
}

std::optional<SmallVector<CtorKey, 4>>
constructorsForType(Sema &S, QualType Type, ArrayRef<PatternRow> Matrix,
                    const CoveragePattern &Candidate, ConstructorDomain Domain,
                    MatchWitnessContext *WitnessContext) {
  Type = Type.getNonReferenceType().getUnqualifiedType();
  SmallVector<CtorKey, 4> Ctors;

  if (Type->isVoidType()) {
    Ctors.push_back(CtorKey::productCtor(0));
    return Ctors;
  }

  if (Type->isBooleanType()) {
    Ctors.push_back(CtorKey::boolCtor(false));
    Ctors.push_back(CtorKey::boolCtor(true));
    return Ctors;
  }

  if (Type->isIntegerType() && !Type->isEnumeralType()) {
    std::optional<IntegralValueDomain> ValueDomain =
        integralValueDomain(S.Context, Type);
    if (!ValueDomain)
      return std::nullopt;
    if (auto Values = rangePartitionValues(*ValueDomain, Matrix, Candidate)) {
      for (llvm::APSInt &Value : *Values)
        Ctors.push_back(CtorKey::integerCtor(std::move(Value)));
      return Ctors;
    }

    auto AddPatternValue = [&](const CoveragePattern &P) {
      if (P.K != CoveragePattern::Ctor || P.C.K != CtorKey::Integer)
        return;
      if (!ValueDomain->contains(P.C.IntegralValue))
        return;
      bool Seen = llvm::any_of(Ctors, [&](const CtorKey &C) {
        return C.K == CtorKey::Integer && C.IntegralValue == P.C.IntegralValue;
      });
      if (!Seen)
        Ctors.push_back(CtorKey::integerCtor(P.C.IntegralValue));
    };
    AddPatternValue(Candidate);
    for (const PatternRow &Row : Matrix) {
      if (!Row.empty())
        AddPatternValue(Row.front());
    }

    SmallVector<llvm::APSInt, 4> Values;
    for (const CtorKey &C : Ctors)
      Values.push_back(C.IntegralValue);
    llvm::sort(Values, [](const llvm::APSInt &LHS, const llvm::APSInt &RHS) {
      return llvm::APSInt::compareValues(LHS, RHS) < 0;
    });
    if (std::optional<llvm::APSInt> Missing =
            firstMissingValueInRange(*ValueDomain, Values))
      Ctors.push_back(CtorKey::integerRestCtor(std::move(*Missing)));
    return Ctors;
  }

  if (Type->isEnumeralType()) {
    const EnumDecl *ED = Type->castAsEnumDecl()->getDefinition();
    if (!ED || !ED->isCompleteDefinition())
      return std::nullopt;
    std::optional<IntegralValueDomain> ValueDomain =
        integralValueDomain(S.Context, Type);
    if (!ValueDomain)
      return std::nullopt;

    auto AddEnumValue = [&](llvm::APSInt Value,
                            const EnumConstantDecl *Enumerator = nullptr) {
      Value = convertToIntegerLikeType(S.Context, std::move(Value), Type);
      auto Existing = llvm::find_if(Ctors, [&](const CtorKey &C) {
        return C.K == CtorKey::Enum && C.IntegralValue == Value;
      });
      if (Existing == Ctors.end())
        Ctors.push_back(CtorKey::enumCtor(std::move(Value), Enumerator));
      else if (!Existing->Enumerator)
        Existing->Enumerator = Enumerator;
    };

    for (const EnumConstantDecl *ECD : ED->enumerators()) {
      // Follow switch diagnostics for now: an unavailable enumerator cannot be
      // named, so it is not required coverage. Requiring a wildcard for such
      // values remains an open design question for hard exhaustiveness.
      if (ECD->getAvailability() == AR_Unavailable)
        continue;
      AddEnumValue(ECD->getInitVal(), ECD);
    }

    if (Domain == ConstructorDomain::RequiredAndResidual) {
      if (auto Values = rangePartitionValues(*ValueDomain, Matrix, Candidate)) {
        for (llvm::APSInt &Value : *Values)
          AddEnumValue(std::move(Value));
        return Ctors;
      }
      auto AddPatternValue = [&](const CoveragePattern &P) {
        if (P.K != CoveragePattern::Ctor || P.C.K != CtorKey::Enum)
          return;
        if (ValueDomain->contains(P.C.IntegralValue))
          AddEnumValue(P.C.IntegralValue, P.C.Enumerator);
      };
      AddPatternValue(Candidate);
      for (const PatternRow &Row : Matrix) {
        if (!Row.empty())
          AddPatternValue(Row.front());
      }

      SmallVector<llvm::APSInt, 4> Values;
      for (const CtorKey &C : Ctors) {
        if (C.K == CtorKey::Enum)
          Values.push_back(C.IntegralValue);
      }
      llvm::sort(Values, [](const llvm::APSInt &LHS, const llvm::APSInt &RHS) {
        return llvm::APSInt::compareValues(LHS, RHS) < 0;
      });

      // Unnamed enum values are useful to match but are not required coverage.
      if (firstMissingValueInRange(*ValueDomain, Values))
        Ctors.push_back(CtorKey::enumRestCtor());
    }
    return Ctors;
  }

  bool HasSequence = false;
  unsigned MaxPrefix = 0, MaxSuffix = 0;
  QualType ElementType = S.Context.DependentTy;
  SmallVector<unsigned, 4> Lengths;
  auto AddSequence = [&](const CoveragePattern &P) {
    if ((P.K != CoveragePattern::Ctor && P.K != CoveragePattern::Sequence) ||
        P.C.K != CtorKey::Sequence)
      return;
    HasSequence = true;
    if (!P.FieldTypes.empty())
      ElementType = P.FieldTypes.front();
    if (P.K == CoveragePattern::Sequence) {
      MaxPrefix = std::max(MaxPrefix, P.SequencePrefix);
      MaxSuffix = std::max(MaxSuffix, P.C.Arity - P.SequencePrefix);
    } else {
      Lengths.push_back(P.C.Arity);
      Lengths.push_back(P.C.Arity + 1);
    }
  };
  AddSequence(Candidate);
  for (const PatternRow &Row : Matrix)
    if (!Row.empty())
      AddSequence(Row.front());
  if (HasSequence) {
    // Prefix and suffix positions can overlap only at these short lengths.
    // Above them, fixed lengths and the intervals between them suffice.
    for (unsigned I = 0; I <= MaxPrefix + MaxSuffix + 1; ++I)
      Lengths.push_back(I);
    llvm::sort(Lengths);
    Lengths.erase(std::unique(Lengths.begin(), Lengths.end()), Lengths.end());
    for (unsigned Length : Lengths)
      Ctors.push_back(CtorKey::sequenceCtor(Length, {ElementType}));
    return Ctors;
  }

  auto AddProduct = [&](const CoveragePattern &P) -> bool {
    if (P.K != CoveragePattern::Ctor || P.C.K != CtorKey::Product)
      return false;
    Ctors.push_back(P.C);
    return true;
  };

  if (AddProduct(Candidate))
    return Ctors;
  for (const PatternRow &Row : Matrix) {
    if (!Row.empty() && AddProduct(Row.front()))
      return Ctors;
  }

  auto AddAlternativeDomain = [&](const MatchAlternativeDomain *Alternatives,
                                  const MatchAlternativeProjectionInfo *Info) {
    for (unsigned I = 0; I < Alternatives->States.size(); ++I)
      Ctors.push_back(CtorKey::alternativeCtor(Alternatives, I, Info));
    // A protocol can advertise an out-of-range state, such as a valueless
    // variant, without making that state required for exhaustiveness.
    if (Domain == ConstructorDomain::RequiredAndResidual &&
        !Alternatives->IsExhaustive)
      Ctors.push_back(CtorKey::alternativeRestCtor(Alternatives->TraitsType));
  };
  auto AddAlternatives = [&](const CoveragePattern &P) -> bool {
    if (P.K != CoveragePattern::Ctor || P.C.K != CtorKey::Alternative)
      return false;
    AddAlternativeDomain(P.C.AlternativeDomain, P.C.Alternatives);
    return true;
  };

  if (AddAlternatives(Candidate))
    return Ctors;
  for (const PatternRow &Row : Matrix) {
    if (!Row.empty() && AddAlternatives(Row.front()))
      return Ctors;
  }

  if (WitnessContext)
    if (const auto *Alternatives = WitnessContext->getDomain(S, Type)) {
      AddAlternativeDomain(Alternatives, /*Info=*/nullptr);
      return Ctors;
    }

  std::optional<CtorKey> OpenPrototype;
  SmallVector<std::pair<QualType, bool>, 4> OpenTypes;
  bool HasOpenEmpty = false;
  auto AddOpenAlternative = [&](const CoveragePattern &P) {
    bool IsOpen =
        P.K == CoveragePattern::Ctor && (P.C.K == CtorKey::OpenAlternative ||
                                         P.C.K == CtorKey::OpenAlternativeRest ||
                                         P.C.K == CtorKey::OpenAlternativeEmpty);
    if (!IsOpen)
      return;
    if (!OpenPrototype)
      OpenPrototype = P.C;
    if (P.K == CoveragePattern::Ctor && P.C.K == CtorKey::OpenAlternative &&
        llvm::none_of(OpenTypes, [&](const auto &Entry) {
          return Entry.second == P.C.IsOpenAlternativeInitialization &&
                 S.Context.hasSameType(Entry.first, P.C.OpenAlternativeType);
        }))
      OpenTypes.emplace_back(P.C.OpenAlternativeType,
                             P.C.IsOpenAlternativeInitialization);
    HasOpenEmpty |= P.C.K == CtorKey::OpenAlternativeEmpty;
  };

  AddOpenAlternative(Candidate);
  for (const PatternRow &Row : Matrix)
    if (!Row.empty())
      AddOpenAlternative(Row.front());
  if (OpenPrototype) {
    for (auto [Type, IsInitialization] : OpenTypes)
      Ctors.push_back(CtorKey::openAlternativeCtor(
          OpenPrototype->AlternativeOwnerType, Type, IsInitialization));
    Ctors.push_back(
        CtorKey::openAlternativeRestCtor(OpenPrototype->AlternativeOwnerType));
    if (HasOpenEmpty)
      Ctors.push_back(CtorKey::openAlternativeEmptyCtor(
          OpenPrototype->AlternativeOwnerType));
    return Ctors;
  }

  return std::nullopt;
}

Usefulness isUseful(Sema &S, ArrayRef<PatternRow> Matrix, PatternRow Candidate,
                    TypeRow Types, ConstructorDomain Domain,
                    SmallVectorImpl<CtorKey> *Witness,
                    MatchWitnessContext *WitnessContext = nullptr) {
  if (Candidate.empty())
    return Matrix.empty() ? Usefulness::Useful : Usefulness::NotUseful;
  if (Types.empty() || Types.front().isNull())
    return Usefulness::MaybeUseful;

  const CoveragePattern &Head = Candidate.front();
  if (Head.K == CoveragePattern::Opaque) {
    Candidate.front() = CoveragePattern::wild(Head.Loc);
    Usefulness Remaining = isUseful(
        S, Matrix, std::move(Candidate), std::move(Types),
        ConstructorDomain::RequiredAndResidual, nullptr, WitnessContext);
    return Remaining == Usefulness::NotUseful ? Usefulness::NotUseful
                                              : Usefulness::MaybeUseful;
  }

  auto CheckConstructors = [&](ArrayRef<CtorKey> Ctors) {
    bool AnyMaybeUseful = false;
    for (const CtorKey &C : Ctors) {
      SmallVector<PatternRow, 8> SpecializedMatrix;
      for (const PatternRow &Row : Matrix) {
        if (Row.empty())
          continue;
        PatternRow Specialized;
        TypeRow SpecializedTypes;
        if (!specializePattern(Row.front(), C, Specialized, SpecializedTypes))
          continue;
        Specialized.append(Row.begin() + 1, Row.end());
        SpecializedMatrix.push_back(std::move(Specialized));
      }

      PatternRow SpecializedCandidate;
      TypeRow SpecializedTypes;
      if (!specializePattern(Head, C, SpecializedCandidate, SpecializedTypes))
        continue;
      SpecializedCandidate.append(Candidate.begin() + 1, Candidate.end());
      SpecializedTypes.append(Types.begin() + 1, Types.end());

      bool UncoveredAlternative =
          C.K == CtorKey::Alternative &&
          C.AlternativeDomain->States[C.AlternativeIndex].isProjectable() &&
          SpecializedMatrix.empty();
      if (UncoveredAlternative) {
        assert(!SpecializedCandidate.empty() && !SpecializedTypes.empty());
        SpecializedCandidate.erase(SpecializedCandidate.begin());
        SpecializedTypes.erase(SpecializedTypes.begin());
      }

      SmallVector<CtorKey, 4> SubWitness;
      Usefulness Result =
          isUseful(S, SpecializedMatrix, std::move(SpecializedCandidate),
                   std::move(SpecializedTypes), Domain,
                   Witness ? &SubWitness : nullptr, WitnessContext);
      if (Result == Usefulness::Useful) {
        if (Witness) {
          Witness->push_back(C);
          if (UncoveredAlternative)
            Witness->push_back(CtorKey::wildcardCtor());
          Witness->append(SubWitness.begin(), SubWitness.end());
        }
        return Usefulness::Useful;
      }
      AnyMaybeUseful |= Result == Usefulness::MaybeUseful;
    }

    return AnyMaybeUseful ? Usefulness::MaybeUseful : Usefulness::NotUseful;
  };

  if (Head.K == CoveragePattern::Ctor) {
    CtorKey Ctor = Head.C;
    return CheckConstructors(ArrayRef(Ctor));
  }

  auto KnownCtors = constructorsForType(S, Types.front(), Matrix, Head, Domain,
                                        WitnessContext);
  if (KnownCtors)
    return CheckConstructors(*KnownCtors);

  SmallVector<PatternRow, 8> DefaultMatrix;
  for (const PatternRow &Row : Matrix) {
    if (Row.empty() || Row.front().K != CoveragePattern::Wild)
      continue;
    PatternRow DefaultRow;
    DefaultRow.append(Row.begin() + 1, Row.end());
    DefaultMatrix.push_back(std::move(DefaultRow));
  }

  Candidate.erase(Candidate.begin());
  Types.erase(Types.begin());
  SmallVector<CtorKey, 4> SubWitness;
  Usefulness Result =
      isUseful(S, DefaultMatrix, std::move(Candidate), std::move(Types), Domain,
               Witness ? &SubWitness : nullptr, WitnessContext);
  if (Result == Usefulness::Useful && Witness) {
    Witness->push_back(CtorKey::wildcardCtor());
    Witness->append(SubWitness.begin(), SubWitness.end());
  }
  return Result;
}

std::string printCtor(const CtorKey &C) {
  switch (C.K) {
  case CtorKey::Wildcard:
    return "_";
  case CtorKey::Bool:
    return C.BoolValue ? "true" : "false";
  case CtorKey::Integer:
  case CtorKey::IntegerRest: {
    SmallString<32> Str;
    C.IntegralValue.toString(Str, 10);
    return std::string(Str);
  }
  case CtorKey::Enum: {
    if (C.Enumerator)
      return C.Enumerator->getNameAsString();
    SmallString<32> Str;
    C.IntegralValue.toString(Str, 10);
    return std::string(Str);
  }
  case CtorKey::EnumRest:
    return "_";
  case CtorKey::Product:
  case CtorKey::Sequence:
    return "_";
  case CtorKey::Alternative:
  case CtorKey::OpenAlternative:
    llvm_unreachable("alternative constructors are printed recursively");
  case CtorKey::AlternativeRest:
  case CtorKey::OpenAlternativeRest:
    return "_";
  case CtorKey::OpenAlternativeEmpty:
    return "{}";
  }
  llvm_unreachable("unhandled constructor kind");
}

std::string printTypePattern(ASTContext &Context, QualType Type) {
  Type = Type.getDesugaredType(Context);
  if (Type->hasUnnamedOrLocalType())
    return "_";
  return Type.getAsString(Context.getPrintingPolicy());
}

std::string printExpressionPattern(ASTContext &Context, const Expr *E) {
  std::string Result;
  llvm::raw_string_ostream OS(Result);
  PrintingPolicy Policy = Context.getPrintingPolicy();
  Policy.FullyQualifiedName = true;
  Policy.UseEnumerators = true;
  if (const auto *Constant = dyn_cast<ConstantExpr>(E);
      Constant && Constant->hasAPValueResult()) {
    const auto *Opaque = dyn_cast<OpaqueValueExpr>(Constant->getSubExpr());
    if (Opaque && !Opaque->getSourceExpr()) {
      TemplateArgument Value(Context, E->getType(),
                             Constant->getAPValueResult());
      if (Value.getKind() == TemplateArgument::StructuralValue &&
          E->getType()->isRecordType())
        E->getType().getUnqualifiedType().print(OS, Policy);
      Value.print(Policy, OS, /*IncludeType=*/true);
      return Result;
    }
  }
  E->printPretty(OS, nullptr, Policy);
  return Result;
}

std::string printWitnessPattern(ASTContext &Context, ArrayRef<CtorKey> Witness,
                                unsigned &Offset) {
  if (Offset == Witness.size())
    return "_";

  const CtorKey &C = Witness[Offset++];
  if (C.K == CtorKey::Alternative) {
    const MatchAlternativeState &State =
        C.AlternativeDomain->States[C.AlternativeIndex];
    if (State.IsEmpty)
      return "{}";
    if (State.ValueDeclaration &&
        !State.ValueDeclaration->getDeclName().isEmpty())
      return State.ValueDeclaration->getQualifiedNameAsString();
    if (State.Value)
      return printExpressionPattern(Context, State.Value);
    if (State.isProjectable()) {
      if (Offset < Witness.size() && Witness[Offset].K == CtorKey::Wildcard) {
        ++Offset;
        if (!C.Alternatives)
          return "{ " + printTypePattern(Context, State.Type) + ": _ }";
        return "{ " +
               printTypePattern(Context,
                                C.Alternatives->Types[C.AlternativeIndex]) +
               " }";
      }
      return "{ " + printWitnessPattern(Context, Witness, Offset) + " }";
    }
    if (C.Alternatives && C.Alternatives->HasParameterizedIndexName)
      return "{ .index<" + llvm::utostr(C.AlternativeIndex) + "> }";
    return "_";
  }
  if (C.K == CtorKey::OpenAlternative) {
    if (C.IsOpenAlternativeInitialization)
      return "{ " + printTypePattern(Context, C.OpenAlternativeType) + " _ }";
    if (Offset < Witness.size() && Witness[Offset].K == CtorKey::Wildcard) {
      ++Offset;
      return "{ " + printTypePattern(Context, C.OpenAlternativeType) + ": _ }";
    }
    return "{ " + printTypePattern(Context, C.OpenAlternativeType) + ": " +
           printWitnessPattern(Context, Witness, Offset) + " }";
  }
  if (C.K == CtorKey::OpenAlternativeRest)
    return "_";
  if (C.K == CtorKey::OpenAlternativeEmpty)
    return "{}";
  if (C.K != CtorKey::Product && C.K != CtorKey::Sequence)
    return printCtor(C);

  std::string Result = "[";
  for (unsigned I = 0; I < C.Arity; ++I) {
    if (I != 0)
      Result += ", ";
    Result += printWitnessPattern(Context, Witness, Offset);
  }
  Result += "]";
  return Result;
}

std::string printWitness(ASTContext &Context, ArrayRef<CtorKey> Witness) {
  unsigned Offset = 0;
  return printWitnessPattern(Context, Witness, Offset);
}

bool hasGuard(const MatchCaseInstantiation &Case) {
  return Case.Guard.hasGuard() || Case.IfLoc.isValid();
}

bool isResolvedForExhaustiveness(
    MatchPattern *Pattern,
    const MatchPatternInstantiation *PatternInstantiation) {
  ExprDependence Dependence = Pattern->getDependence();
  if (static_cast<bool>(Dependence & ExprDependence::Error))
    return false;
  if (!static_cast<bool>(Dependence & ExprDependence::Instantiation))
    return true;

  Pattern = Pattern->IgnoreParens();
  auto *Decomposition = dyn_cast<DecompositionPattern>(Pattern);
  if (!Decomposition)
    return false;

  const MatchPatternInfo *Info = PatternInstantiation->find(Decomposition);
  if (!Info || !Info->HasExpandedPatterns)
    return false;
  return llvm::all_of(
      PatternInstantiation->getDecompositionPatterns(Decomposition),
      [&](MatchPattern *Element) {
        return isResolvedForExhaustiveness(Element, PatternInstantiation);
      });
}

} // namespace

struct Sema::MatchUsefulnessContext::Impl {
  struct Candidate {
    unsigned CaseIndex;
    bool ContributesCoverage;
    CoveragePatterns Patterns;
  };

  TypeRow InitialTypes;
  SmallVector<PatternRow, 8> CoverageMatrix;
  SmallVector<Candidate, 16> Candidates;
  bool HasUnresolvedPattern = false;

  explicit Impl(QualType SubjectType) { InitialTypes.push_back(SubjectType); }

  Usefulness addCandidate(Sema &S, unsigned CaseIndex,
                          CoveragePatterns Patterns, bool ContributesCoverage,
                          bool ClassifyContinuation) {
    bool AnyUseful = false;
    bool AnyMaybeUseful = false;
    for (const CoveragePattern &Pattern : Patterns) {
      PatternRow Row;
      Row.push_back(Pattern);
      if (ClassifyContinuation) {
        Usefulness Result =
            isUseful(S, CoverageMatrix, Row, InitialTypes,
                     ConstructorDomain::RequiredAndResidual, nullptr);
        AnyUseful |= Result == Usefulness::Useful;
        AnyMaybeUseful |= Result == Usefulness::MaybeUseful;
      }

      if (ContributesCoverage && Pattern.K != CoveragePattern::Opaque)
        CoverageMatrix.push_back(std::move(Row));
    }

    Candidates.push_back(
        {CaseIndex, ContributesCoverage, std::move(Patterns)});
    if (AnyUseful)
      return Usefulness::Useful;
    if (AnyMaybeUseful)
      return Usefulness::MaybeUseful;
    return Usefulness::NotUseful;
  }
};

Sema::MatchUsefulnessContext::MatchUsefulnessContext(QualType SubjectType)
    : State(std::make_unique<Impl>(SubjectType)) {}

Sema::MatchUsefulnessContext::~MatchUsefulnessContext() = default;

Sema::MatchPatternUsefulness Sema::UpdateMatchUsefulness(
    MatchUsefulnessContext &Context, MatchPattern *Pattern,
    const MatchPatternInstantiation *PatternInstantiation, unsigned CaseIndex,
    bool ContributesCoverage) {
  MatchUsefulnessContext::Impl &State = *Context.State;
  State.HasUnresolvedPattern |= static_cast<bool>(
      Pattern->getDependence() &
      (ExprDependence::Instantiation | ExprDependence::Error));
  CoveragePatterns Patterns = makePatterns(*this, Pattern, PatternInstantiation,
                                           State.InitialTypes.front());
  Usefulness Result = State.addCandidate(*this, CaseIndex, std::move(Patterns),
                                         ContributesCoverage,
                                         /*ClassifyContinuation=*/true);
  if (Result == Usefulness::Useful)
    return MatchPatternUsefulness::Useful;
  if (Result == Usefulness::MaybeUseful)
    return MatchPatternUsefulness::MaybeUseful;
  return MatchPatternUsefulness::NotUseful;
}

bool Sema::TryPruneCoveredMatchSubject(MatchUsefulnessContext &Context,
                                       SourceLocation Loc, unsigned CaseIndex) {
  MatchUsefulnessContext::Impl &State = *Context.State;
  if (State.CoverageMatrix.empty())
    return false;

  CoveragePattern Domain = CoveragePattern::wild(Loc);
  PatternRow Row;
  Row.push_back(Domain);
  if (isUseful(*this, State.CoverageMatrix, Row, State.InitialTypes,
               ConstructorDomain::RequiredAndResidual,
               nullptr) != Usefulness::NotUseful)
    return false;

  State.addCandidate(*this, CaseIndex, CoveragePatterns{std::move(Domain)},
                     /*ContributesCoverage=*/false,
                     /*ClassifyContinuation=*/false);
  return true;
}

Sema::MatchPatternUsefulness
Sema::ClassifyMatchCandidateDomain(const MatchUsefulnessContext &Context,
                                   const MatchCandidateDomain &Candidate) {
  const MatchUsefulnessContext::Impl &State = *Context.State;
  if (State.CoverageMatrix.empty())
    return MatchPatternUsefulness::Useful;

  CoveragePattern Domain =
      makeCandidateDomainPattern(Candidate.RootPattern, Candidate)
          .value_or(
              CoveragePattern::wild(Candidate.RootPattern->getBeginLoc()));
  PatternRow Row;
  Row.push_back(Domain);
  Usefulness Result =
      isUseful(*this, State.CoverageMatrix, Row, State.InitialTypes,
               ConstructorDomain::RequiredAndResidual, nullptr);
  if (Result == Usefulness::Useful)
    return MatchPatternUsefulness::Useful;
  if (Result == Usefulness::MaybeUseful)
    return MatchPatternUsefulness::MaybeUseful;

  return MatchPatternUsefulness::NotUseful;
}

void Sema::RecordCoveredMatchCandidateDomain(
    MatchUsefulnessContext &Context, const MatchCandidateDomain &Candidate,
    unsigned CaseIndex) {
  CoveragePattern Domain =
      makeCandidateDomainPattern(Candidate.RootPattern, Candidate)
          .value_or(
              CoveragePattern::wild(Candidate.RootPattern->getBeginLoc()));
  Context.State->addCandidate(*this, CaseIndex,
                              CoveragePatterns{std::move(Domain)},
                              /*ContributesCoverage=*/false,
                              /*ClassifyContinuation=*/false);
}

std::optional<Sema::MatchExhaustivenessResult>
Sema::FinalizeMatchUsefulness(MatchUsefulnessContext &UsefulnessContext,
                              Expr *Subject, ArrayRef<MatchCase> Cases,
                              bool DiagnoseExhaustiveness) {
  MatchUsefulnessContext::Impl &State = *UsefulnessContext.State;
  if (!Subject || Subject->isTypeDependent() || State.HasUnresolvedPattern)
    return std::nullopt;

  QualType SubjectType = Subject->getType();
  SmallVector<PatternRow, 8> DefiniteMatrix;

  for (unsigned I = 0; I < State.Candidates.size();) {
    assert(State.Candidates[I].CaseIndex < Cases.size());
    unsigned CaseIndex = State.Candidates[I].CaseIndex;
    unsigned GroupEnd = I + 1;
    while (GroupEnd < State.Candidates.size() &&
           State.Candidates[GroupEnd].CaseIndex == CaseIndex)
      ++GroupEnd;

    bool AnyPattern = false;
    bool AnyUseful = false;
    bool AnyMaybeUseful = false;
    struct OrAlternativeUsefulness {
      const OrPattern *Pattern;
      unsigned Index;
      SourceLocation Loc;
      bool Useful = false;
      bool MaybeUseful = false;
    };
    SmallVector<OrAlternativeUsefulness, 4> OrUsefulness;
    SmallVector<PatternRow, 8> IntraCaseMatrix(DefiniteMatrix.begin(),
                                               DefiniteMatrix.end());
    for (unsigned J = I; J < GroupEnd; ++J) {
      const MatchUsefulnessContext::Impl::Candidate &Candidate =
          State.Candidates[J];
      const CoveragePatterns &Patterns = Candidate.Patterns;
      AnyPattern |= !Patterns.empty();
      for (const CoveragePattern &Pattern : Patterns) {
        PatternRow Row;
        Row.push_back(Pattern);
        Usefulness Result =
            isUseful(*this, IntraCaseMatrix, Row, State.InitialTypes,
                     ConstructorDomain::RequiredAndResidual, nullptr);
        AnyUseful |= Result == Usefulness::Useful;
        AnyMaybeUseful |= Result == Usefulness::MaybeUseful;
        for (const CoveragePattern::OrAlternative &Alternative :
             Pattern.OrAlternatives) {
          auto Existing = llvm::find_if(OrUsefulness, [&](const auto &Use) {
            return Use.Pattern == Alternative.Pattern &&
                   Use.Index == Alternative.Index;
          });
          if (Existing == OrUsefulness.end()) {
            OrUsefulness.push_back(
                {Alternative.Pattern, Alternative.Index, Alternative.Loc});
            Existing = std::prev(OrUsefulness.end());
          }
          Existing->Useful |= Result == Usefulness::Useful;
          Existing->MaybeUseful |= Result == Usefulness::MaybeUseful;
        }
        if (Pattern.K != CoveragePattern::Opaque)
          IntraCaseMatrix.push_back(Row);
      }
      if (!Candidate.ContributesCoverage || Cases[CaseIndex].MaybeUseful)
        continue;
      for (const CoveragePattern &Pattern : Patterns) {
        if (Pattern.K == CoveragePattern::Opaque)
          continue;
        PatternRow Row;
        Row.push_back(Pattern);
        DefiniteMatrix.push_back(std::move(Row));
      }
    }
    bool GroupIsMaybeUseful = Cases[CaseIndex].MaybeUseful;
    if (!GroupIsMaybeUseful && !AnyPattern)
      Diag(Cases[CaseIndex].Pattern->getBeginLoc(),
           diag::err_match_case_impossible)
          << SubjectType;
    else if (!GroupIsMaybeUseful && !AnyUseful && !AnyMaybeUseful)
      Diag(Cases[CaseIndex].Pattern->getBeginLoc(),
           diag::warn_match_case_redundant);
    else if (!GroupIsMaybeUseful)
      for (const OrAlternativeUsefulness &Alternative : OrUsefulness)
        if (!Alternative.Useful && !Alternative.MaybeUseful)
          Diag(Alternative.Loc, diag::warn_or_pattern_alternative_redundant);
    I = GroupEnd;
  }

  PatternRow WildRow;
  WildRow.push_back(CoveragePattern::wild(Subject->getBeginLoc()));
  Usefulness Exhaustive =
      isUseful(*this, State.CoverageMatrix, WildRow, State.InitialTypes,
               ConstructorDomain::Required, nullptr);
  if (DiagnoseExhaustiveness && Exhaustive == Usefulness::Useful) {
    MatchWitnessContext WitnessContext{Subject->getBeginLoc(), {}};
    SmallVector<CtorKey, 4> Witness;
    std::string Missing = "_";
    if (isUseful(*this, State.CoverageMatrix, WildRow, State.InitialTypes,
                 ConstructorDomain::Required, &Witness,
                 &WitnessContext) == Usefulness::Useful)
      Missing = printWitness(Context, Witness);
    Diag(Subject->getBeginLoc(), diag::err_match_not_exhaustive)
        << true << Missing << SubjectType;
  }

  bool IsFullyCovered =
      isUseful(*this, State.CoverageMatrix, WildRow, State.InitialTypes,
               ConstructorDomain::RequiredAndResidual,
               nullptr) == Usefulness::NotUseful;
  return MatchExhaustivenessResult{Exhaustive == Usefulness::NotUseful,
                                   IsFullyCovered};
}

std::optional<Sema::MatchExhaustivenessResult>
Sema::CheckMatchExhaustiveness(Expr *Subject, ArrayRef<MatchCase> Cases,
                               ArrayRef<MatchCaseInstantiation> Instantiations,
                               bool DiagnoseExhaustiveness,
                               bool UseResolvedInstantiationDependentPatterns) {
  if (!Subject || Subject->isTypeDependent() ||
      llvm::any_of(Instantiations, [&](const MatchCaseInstantiation &Case) {
        if (!UseResolvedInstantiationDependentPatterns)
          return static_cast<bool>(
              Case.Pattern->getDependence() &
              (ExprDependence::Instantiation | ExprDependence::Error));
        return !isResolvedForExhaustiveness(Case.Pattern,
                                            Case.PatternInstantiation);
      }))
    return std::nullopt;

  MatchUsefulnessContext Usefulness(Subject->getType());
  for (const MatchCaseInstantiation &Case : Instantiations) {
    CoveragePatterns Patterns = makePatterns(
        *this, Case.Pattern, Case.PatternInstantiation, Subject->getType());
    Usefulness.State->addCandidate(*this, Case.CaseIndex, std::move(Patterns),
                                   /*ContributesCoverage=*/!hasGuard(Case),
                                   /*ClassifyContinuation=*/false);
  }
  return FinalizeMatchUsefulness(Usefulness, Subject, Cases,
                                 DiagnoseExhaustiveness);
}
