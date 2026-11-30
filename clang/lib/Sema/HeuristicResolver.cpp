//===--- HeuristicResolver.cpp ---------------------------*- C++-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "clang/Sema/HeuristicResolver.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/DynamicRecursiveASTVisitor.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/TemplateBase.h"
#include "clang/AST/TemplateName.h"
#include "clang/AST/Type.h"
#include "clang/Sema/Sema.h"
#include "clang/Sema/Template.h"
#include "llvm/Support/SaveAndRestore.h"

namespace clang {

namespace {

// A declaration found by name lookup, together with the type naming the class
// it was found in, if known.
// Name lookup in a dependent type happens in the primary template (see
// HeuristicResolverImpl::resolveDependentMember()), which discards the
// template arguments the type was written with. `Owner` keeps them, so that
// they can be substituted back into the types of what was found (see
// HeuristicResolverImpl::substituteOwnerArguments()).
struct FoundDecl {
  const NamedDecl *Decl;
  QualType Owner;
};
using FoundDecls = std::vector<FoundDecl>;

std::vector<const NamedDecl *> stripOwners(const FoundDecls &Found) {
  std::vector<const NamedDecl *> Result;
  Result.reserve(Found.size());
  for (const FoundDecl &FD : Found)
    Result.push_back(FD.Decl);
  return Result;
}

// Helper class for implementing HeuristicResolver.
// Unlike HeuristicResolver which is a long-lived class,
// a new instance of this class is created for every external
// call into a HeuristicResolver operation. That allows this
// class to store state that's local to such a top-level call,
// particularly "recursion protection sets" that keep track of
// nodes that have already been seen to avoid infinite recursion.
class HeuristicResolverImpl {
public:
  HeuristicResolverImpl(ASTContext &Ctx, Sema *S) : Ctx(Ctx), S(S) {}

  // These functions match the public interface of HeuristicResolver
  // (but aren't const since they may modify the recursion protection sets).
  // Those returning declarations also return the type of the class each one
  // was found in, see FoundDecl.
  FoundDecls resolveMemberExpr(const CXXDependentScopeMemberExpr *ME);
  FoundDecls resolveDeclRefExpr(const DependentScopeDeclRefExpr *RE);
  FoundDecls resolveCalleeOfCallExpr(const CallExpr *CE);
  // `Owner` is the type of the class in which `UUVD` was found, if known.
  FoundDecls resolveUsingValueDecl(const UnresolvedUsingValueDecl *UUVD,
                                   QualType Owner = QualType());
  FoundDecls resolveDependentNameType(const DependentNameType *DNT);
  FoundDecls
  resolveTemplateSpecializationType(const TemplateSpecializationType *TST);
  QualType resolveNestedNameSpecifierToType(NestedNameSpecifier NNS);
  QualType getPointeeType(QualType T);
  // `Owner` is the type naming `RD`, if known.
  FoundDecls
  lookupDependentName(CXXRecordDecl *RD, QualType Owner, DeclarationName Name,
                      llvm::function_ref<bool(const NamedDecl *ND)> Filter);
  // If `Named` is not null, it is set to the type naming the returned class,
  // with any template arguments it was named with.
  TagDecl *resolveTypeToTagDecl(QualType T, QualType *Named = nullptr);
  QualType simplifyType(QualType Type, const Expr *E, bool UnwrapPointer);
  QualType resolveExprToType(const Expr *E);
  FunctionProtoTypeLoc getFunctionProtoTypeLoc(const Expr *Fn);

private:
  ASTContext &Ctx;
  // If not null, used to substitute template arguments; see
  // substituteOwnerArguments().
  Sema *S;

  // Recursion protection sets
  llvm::SmallPtrSet<const DependentNameType *, 4> SeenDependentNameTypes;
  // Substituting template arguments into what is found can produce a new
  // dependent name at each step, which the set above does not catch (e.g.
  // `typedef typename X<T *>::type type;` inside `X`), so the depth of nested
  // dependent name resolution is limited as well.
  unsigned DependentNameTypeDepth = 0;

  // Given a tag-decl type and a member name, heuristically resolve the
  // name to one or more declarations.
  // The current heuristic is simply to look up the name in the primary
  // template. This is a heuristic because the template could potentially
  // have specializations that declare different members.
  // Multiple declarations could be returned if the name is overloaded
  // (e.g. an overloaded method in the primary template).
  // This heuristic will give the desired answer in many cases, e.g.
  // for a call to vector<T>::size().
  FoundDecls
  resolveDependentMember(QualType T, DeclarationName Name,
                         llvm::function_ref<bool(const NamedDecl *ND)> Filter);

  FoundDecls resolveExprToDecls(const Expr *E);
  QualType resolveTypeOfCallExpr(const CallExpr *CE);
  QualType resolveDeclToType(const FoundDecl &FD);
  QualType resolveDeclsToType(const FoundDecls &Found);

  bool lookupInDependentBases(
      const CXXRecordDecl *RD, QualType Owner, DeclarationName Name,
      llvm::function_ref<bool(const NamedDecl *ND)> Filter, FoundDecls &Results,
      llvm::SmallPtrSetImpl<const CXXRecordDecl *> &Visiting);

  QualType substituteOwnerArguments(QualType T, QualType Owner);
};

// Convenience lambdas for use as the 'Filter' parameter of
// HeuristicResolver::resolveDependentMember().
const auto NoFilter = [](const NamedDecl *D) { return true; };
const auto NonStaticFilter = [](const NamedDecl *D) {
  return D->isCXXInstanceMember();
};
const auto StaticFilter = [](const NamedDecl *D) {
  return !D->isCXXInstanceMember();
};
const auto ValueFilter = [](const NamedDecl *D) { return isa<ValueDecl>(D); };
const auto TypeFilter = [](const NamedDecl *D) { return isa<TypeDecl>(D); };
const auto TemplateFilter = [](const NamedDecl *D) {
  return isa<TemplateDecl>(D);
};

// If `T` is a template parameter with a default argument, return that default
// argument, otherwise return a null QualType.
// We can't do anything useful with a template parameter itself (e.g. we cannot
// look up member names inside it), so where one turns up, using its default
// argument is a reasonable heuristic: it's what the parameter will be bound to
// unless the instantiation site says otherwise.
// Note that `T` must not be canonicalized: a canonical TemplateTypeParmType
// does not retain its TemplateTypeParmDecl, and so has no default argument to
// offer.
QualType getDefaultTemplateArgument(QualType T) {
  // Use getAs() rather than a dyn_cast, so that we see through sugar such as a
  // member typedef naming the parameter (e.g. `typedef A allocator_type;`).
  const auto *TTPT = T.isNull() ? nullptr : T->getAs<TemplateTypeParmType>();
  if (!TTPT)
    return QualType();
  const auto *TTPD = TTPT->getDecl();
  if (!TTPD || !TTPD->hasDefaultArgument())
    return QualType();
  const auto &DefaultArg = TTPD->getDefaultArgument().getArgument();
  if (DefaultArg.getKind() != TemplateArgument::Type)
    return QualType();
  return DefaultArg.getAsType();
}

// Determines whether a type that refers to the template parameters at depth 0
// would still be dependent after substituting `Args` for them.
class StaysDependentChecker : public DynamicRecursiveASTVisitor {
public:
  StaysDependentChecker(ArrayRef<TemplateArgument> Args) : Args(Args) {}

  bool StaysDependent = false;

  bool VisitTemplateTypeParmType(TemplateTypeParmType *T) override {
    check(T->getDepth(), T->getIndex());
    return !StaysDependent;
  }
  bool VisitTemplateSpecializationType(TemplateSpecializationType *T) override {
    if (const auto *TTPD = dyn_cast_if_present<TemplateTemplateParmDecl>(
            T->getTemplateName().getAsTemplateDecl()))
      check(TTPD->getDepth(), TTPD->getIndex());
    return !StaysDependent;
  }
  bool VisitDeclRefExpr(DeclRefExpr *E) override {
    if (const auto *NTTPD = dyn_cast<NonTypeTemplateParmDecl>(E->getDecl()))
      check(NTTPD->getDepth(), NTTPD->getIndex());
    return !StaysDependent;
  }

private:
  ArrayRef<TemplateArgument> Args;

  void check(unsigned Depth, unsigned Index) {
    if (Depth != 0 || Index >= Args.size() || Args[Index].isDependent())
      StaysDependent = true;
  }
};

// Determines whether Sema can be asked to substitute `Args` (the arguments for
// the template parameters at depth 0) into a type, without the risk of it
// asserting or of it performing instantiations, which would modify the AST.
class SubstitutionSafetyChecker : public DynamicRecursiveASTVisitor {
public:
  SubstitutionSafetyChecker(ArrayRef<TemplateArgument> Args) : Args(Args) {}

  bool Safe = true;

  // Outside of an actual instantiation, substituting into an expression that
  // refers to a declaration (e.g. a function parameter in a `decltype`) can
  // fail to find the declaration's instantiation, so only allow expressions
  // made up of literals and references to non-type template parameters.
  bool TraverseStmt(Stmt *St) override {
    if (!St)
      return true;
    if (isa<IntegerLiteral, CXXBoolLiteralExpr, CharacterLiteral>(St))
      return true;
    if (const auto *DRE = dyn_cast<DeclRefExpr>(St);
        DRE && isa<NonTypeTemplateParmDecl>(DRE->getDecl()))
      return true;
    if (isa<ImplicitCastExpr, ParenExpr, ConstantExpr>(St))
      return DynamicRecursiveASTVisitor::TraverseStmt(St);
    Safe = false;
    return false;
  }

  // Substituting into a dependent name whose qualifier stops being dependent
  // makes Sema look the name up in the qualifier, which can instantiate it.
  bool VisitDependentNameType(DependentNameType *T) override {
    checkQualifier(T->getQualifier());
    return Safe;
  }
  bool VisitTemplateSpecializationType(TemplateSpecializationType *T) override {
    if (const DependentTemplateStorage *DTN =
            T->getTemplateName().getAsDependentTemplateName())
      checkQualifier(DTN->getQualifier());
    return Safe;
  }

private:
  ArrayRef<TemplateArgument> Args;

  void checkQualifier(NestedNameSpecifier NNS) {
    if (NNS.getKind() != NestedNameSpecifier::Kind::Type) {
      Safe = false;
      return;
    }
    StaysDependentChecker Checker(Args);
    Checker.TraverseType(QualType(NNS.getAsType(), 0));
    if (!Checker.StaysDependent)
      Safe = false;
  }
};

TemplateName getReferencedTemplateName(const Type *T) {
  if (const auto *TST = T->getAs<TemplateSpecializationType>()) {
    return TST->getTemplateName();
  }
  if (const auto *DTST = T->getAs<DeducedTemplateSpecializationType>()) {
    return DTST->getTemplateName();
  }
  return TemplateName();
}

// Helper function for HeuristicResolver::resolveDependentMember()
// which takes a possibly-dependent type `T` and heuristically
// resolves it to a CXXRecordDecl in which we can try name lookup.
TagDecl *HeuristicResolverImpl::resolveTypeToTagDecl(QualType QT,
                                                     QualType *Named) {
  if (QT.isNull())
    return nullptr;

  // Resolve a dependent name to the type it names. This is done before
  // canonicalizing below, which would discard the sugar of the template
  // arguments written in its qualifier, such as the declarations of template
  // parameters (whose default arguments may be needed).
  if (const auto *DNT = QT->getAs<DependentNameType>()) {
    QT = resolveDeclsToType(resolveDependentNameType(DNT));
    if (QT.isNull())
      return nullptr;
  }
  if (Named)
    *Named = QT;

  // Unwrap type sugar such as type aliases.
  const Type *T = QT->getCanonicalTypeInternal().getTypePtr();

  if (auto *TD = T->getAsTagDecl()) {
    // Template might not be instantiated yet, fall back to primary template
    // in such cases.
    if (const auto *CTSD = dyn_cast<ClassTemplateSpecializationDecl>(TD)) {
      if (CTSD->getTemplateSpecializationKind() == TSK_Undeclared) {
        return CTSD->getSpecializedTemplate()->getTemplatedDecl();
      }
    }
    return TD;
  }

  TemplateName TN = getReferencedTemplateName(T);
  if (TN.isNull())
    return nullptr;

  const ClassTemplateDecl *TD =
      dyn_cast_or_null<ClassTemplateDecl>(TN.getAsTemplateDecl());
  if (!TD)
    return nullptr;

  return TD->getTemplatedDecl();
}

// `T` is a type named in the declaration of a member of a class template's
// primary template, which was found by name lookup in `Owner`, a
// specialization of that template. Using Sema, substitute the template
// arguments of `Owner` into `T`, giving the type that `T` would have in
// `Owner`.
// Returns `T` itself if there is nothing to substitute, and a null type if
// substitution is not possible, e.g. because there is no Sema, `Owner` is
// unknown, or substitution would be unsafe.
QualType HeuristicResolverImpl::substituteOwnerArguments(QualType T,
                                                         QualType Owner) {
  if (!S || T.isNull() || Owner.isNull())
    return QualType();
  if (!T->isInstantiationDependentType())
    return T;

  ClassTemplateDecl *CTD = nullptr;
  const TemplateSpecializationType *TST =
      Owner->getAsNonAliasTemplateSpecializationType();
  const auto *CTSD = dyn_cast_if_present<ClassTemplateSpecializationDecl>(
      Owner->getAsCXXRecordDecl());
  if (TST) {
    CTD = dyn_cast_if_present<ClassTemplateDecl>(
        TST->getTemplateName().getAsTemplateDecl());
  } else if (CTSD) {
    // An instantiated specialization is looked into directly, so its members
    // have no template parameters of its template to substitute.
    if (CTSD->getTemplateSpecializationKind() != TSK_Undeclared)
      return T;
    CTD = CTSD->getSpecializedTemplate();
  } else {
    // `Owner` does not name a specialization (e.g. it is a class template's
    // injected-class-name, used within the template), so its template
    // parameters stand for themselves.
    return T;
  }
  if (!CTD || CTD->isInvalidDecl())
    return QualType();
  // FIXME: For a class template nested in another template, the template
  // arguments of the enclosing template are needed as well.
  if (CTD->getTemplateParameters()->getDepth() != 0)
    return QualType();

  SourceLocation Loc = CTD->getLocation();
  Sema::SFINAETrap Trap(*S);
  Sema::InstantiatingTemplate Inst(*S, Loc, CTD->getTemplatedDecl());
  if (Inst.isInvalid())
    return QualType();

  // Get the arguments for all of the template's parameters, including defaults
  // for those that `Owner` does not specify.
  SmallVector<TemplateArgument, 4> Args;
  if (TST) {
    TemplateArgumentListInfo ArgInfo(Loc, Loc);
    for (const TemplateArgument &Arg : TST->template_arguments())
      ArgInfo.addArgument(
          S->getTrivialTemplateArgumentLoc(Arg, QualType(), Loc));
    Sema::CheckTemplateArgumentInfo CTAI;
    if (S->CheckTemplateArgumentList(CTD, Loc, ArgInfo, /*DefaultArgs=*/{},
                                     /*PartialTemplateArgs=*/false, CTAI,
                                     /*UpdateArgsWithConversions=*/false) ||
        Trap.hasErrorOccurred())
      return QualType();
    Args = std::move(CTAI.SugaredConverted);
  } else {
    llvm::append_range(Args, CTSD->getTemplateArgs().asArray());
  }

  // Substitute into the canonical type: sugar such as a member typedef of the
  // template would otherwise be kept as is, along with the unsubstituted type
  // it stands for.
  QualType Canonical = T.getCanonicalType();
  SubstitutionSafetyChecker Checker(Args);
  Checker.TraverseType(Canonical);
  if (!Checker.Safe)
    return QualType();
  MultiLevelTemplateArgumentList MLTAL(CTD, Args, /*Final=*/true);
  QualType Result = S->SubstType(Canonical, MLTAL, Loc, DeclarationName());
  if (Result.isNull() || Trap.hasErrorOccurred())
    return QualType();
  // Keep the sugar of `T` if substitution did not change anything.
  return Result == Canonical ? T : Result;
}

QualType HeuristicResolverImpl::resolveDeclToType(const FoundDecl &FD) {
  const NamedDecl *D = FD.Decl;
  if (const auto *TempD = dyn_cast<TemplateDecl>(D)) {
    D = TempD->getTemplatedDecl();
  }
  // Check this before the TypeDecl case below, which a TypedefNameDecl also
  // satisfies: canonicalizing it would discard the TemplateTypeParmDecl that
  // the default argument hangs off.
  if (const auto *TND = dyn_cast<TypedefNameDecl>(D)) {
    QualType Underlying = TND->getUnderlyingType();
    if (QualType Substituted = substituteOwnerArguments(Underlying, FD.Owner);
        !Substituted.isNull())
      Underlying = Substituted;
    if (QualType Default = getDefaultTemplateArgument(Underlying);
        !Default.isNull())
      return Default;
    if (Underlying != TND->getUnderlyingType())
      return Underlying;
  }
  if (const auto *TD = dyn_cast<TypeDecl>(D))
    return Ctx.getCanonicalTypeDeclType(TD);
  if (const auto *VD = dyn_cast<ValueDecl>(D)) {
    QualType T = VD->getType();
    // A function type is left alone: only its return type is of interest
    // (see resolveTypeOfCallExpr()), and substituting into its parameter
    // types and exception specification as well is more likely to fail.
    if (!T->isFunctionType()) {
      if (QualType Substituted = substituteOwnerArguments(T, FD.Owner);
          !Substituted.isNull())
        T = Substituted;
    }
    return T;
  }
  return QualType();
}

QualType HeuristicResolverImpl::resolveDeclsToType(const FoundDecls &Found) {
  if (Found.size() != 1) // Names an overload set -- just bail.
    return QualType();
  return resolveDeclToType(Found[0]);
}

QualType HeuristicResolverImpl::getPointeeType(QualType T) {
  if (T.isNull())
    return QualType();

  if (T->isPointerType())
    return T->castAs<PointerType>()->getPointeeType();

  // Try to handle smart pointer types.

  // Look up operator-> in the primary template. If we find one, it's probably a
  // smart pointer type.
  auto ArrowOps = resolveDependentMember(
      T, Ctx.DeclarationNames.getCXXOperatorName(OO_Arrow), NonStaticFilter);
  if (ArrowOps.empty())
    return QualType();

  // Getting the return type of the found operator-> method decl isn't useful,
  // because we discarded template arguments to perform lookup in the primary
  // template scope, so the return type would just have the form U* where U is a
  // template parameter type.
  // Instead, just handle the common case where the smart pointer type has the
  // form of SmartPtr<X, ...>, and assume X is the pointee type.
  auto *TST = T->getAs<TemplateSpecializationType>();
  if (!TST)
    return QualType();
  if (TST->template_arguments().size() == 0)
    return QualType();
  const TemplateArgument &FirstArg = TST->template_arguments()[0];
  if (FirstArg.getKind() != TemplateArgument::Type)
    return QualType();
  return FirstArg.getAsType();
}

QualType HeuristicResolverImpl::simplifyType(QualType Type, const Expr *E,
                                             bool UnwrapPointer) {
  bool DidUnwrapPointer = false;
  // A type, together with an optional expression whose type it represents
  // which may have additional information about the expression's type
  // not stored in the QualType itself.
  struct TypeExprPair {
    QualType Type;
    const Expr *E = nullptr;
  };
  TypeExprPair Current{Type, E};
  auto SimplifyOneStep = [UnwrapPointer, &DidUnwrapPointer,
                          this](TypeExprPair T) -> TypeExprPair {
    if (UnwrapPointer) {
      if (QualType Pointee = getPointeeType(T.Type); !Pointee.isNull()) {
        DidUnwrapPointer = true;
        return {Pointee};
      }
    }
    if (const auto *RT = T.Type->getAs<ReferenceType>()) {
      // Does not count as "unwrap pointer".
      return {RT->getPointeeType()};
    }
    if (const auto *BT = T.Type->getAs<BuiltinType>()) {
      // If BaseType is the type of a dependent expression, it's just
      // represented as BuiltinType::Dependent which gives us no information. We
      // can get further by analyzing the dependent expression.
      if (T.E && BT->getKind() == BuiltinType::Dependent) {
        return {resolveExprToType(T.E), T.E};
      }
    }
    if (const auto *AT = T.Type->getContainedAutoType()) {
      // If T contains a dependent `auto` type, deduction will not have
      // been performed on it yet. In simple cases (e.g. `auto` variable with
      // initializer), get the approximate type that would result from
      // deduction.
      // FIXME: A more accurate implementation would propagate things like the
      // `const` in `const auto`.
      if (T.E && AT->isUndeducedAutoType()) {
        if (const auto *DRE = dyn_cast<DeclRefExpr>(T.E)) {
          if (const auto *VD = dyn_cast<VarDecl>(DRE->getDecl())) {
            if (auto *Init = VD->getInit())
              return {resolveExprToType(Init), Init};
          }
        }
      }
    }
    if (QualType Default = getDefaultTemplateArgument(T.Type);
        !Default.isNull()) {
      return {Default};
    }

    // Similarly, heuristically replace a template template parameter with its
    // default argument if it has one.
    if (const auto *TST =
            dyn_cast_if_present<TemplateSpecializationType>(T.Type)) {
      if (const auto *TTPD = dyn_cast_if_present<TemplateTemplateParmDecl>(
              TST->getTemplateName().getAsTemplateDecl())) {
        if (TTPD->hasDefaultArgument()) {
          const auto &DefaultArg = TTPD->getDefaultArgument().getArgument();
          if (DefaultArg.getKind() == TemplateArgument::Template) {
            if (const auto *CTD = dyn_cast_if_present<ClassTemplateDecl>(
                    DefaultArg.getAsTemplate().getAsTemplateDecl())) {
              return {Ctx.getCanonicalTagType(CTD->getTemplatedDecl())};
            }
          }
        }
      }
    }

    // Check if the expression refers to an explicit object parameter of
    // templated type. If so, heuristically treat it as having the type of the
    // enclosing class.
    if (!T.Type.isNull() &&
        (T.Type->isUndeducedAutoType() || T.Type->isTemplateTypeParmType())) {
      if (auto *DRE = dyn_cast_if_present<DeclRefExpr>(T.E)) {
        auto *PrDecl = dyn_cast<ParmVarDecl>(DRE->getDecl());
        if (PrDecl && PrDecl->isExplicitObjectParameter()) {
          const auto *Parent =
              dyn_cast<TagDecl>(PrDecl->getDeclContext()->getParent());
          return {Ctx.getCanonicalTagType(Parent)};
        }
      }
    }

    return T;
  };
  // As an additional protection against infinite loops, bound the number of
  // simplification steps.
  size_t StepCount = 0;
  const size_t MaxSteps = 64;
  while (!Current.Type.isNull() && StepCount++ < MaxSteps) {
    TypeExprPair New = SimplifyOneStep(Current);
    if (New.Type == Current.Type)
      break;
    Current = New;
  }
  if (UnwrapPointer && !DidUnwrapPointer)
    return QualType();
  return Current.Type;
}

FoundDecls HeuristicResolverImpl::resolveMemberExpr(
    const CXXDependentScopeMemberExpr *ME) {
  // If the expression has a qualifier, try resolving the member inside the
  // qualifier's type.
  // Note that we cannot use a NonStaticFilter in either case, for a couple
  // of reasons:
  //   1. It's valid to access a static member using instance member syntax,
  //      e.g. `instance.static_member`.
  //   2. We can sometimes get a CXXDependentScopeMemberExpr for static
  //      member syntax too, e.g. if `X::static_member` occurs inside
  //      an instance method, it's represented as a CXXDependentScopeMemberExpr
  //      with `this` as the base expression as `X` as the qualifier
  //      (which could be valid if `X` names a base class after instantiation).
  if (NestedNameSpecifier NNS = ME->getQualifier()) {
    if (QualType QualifierType = resolveNestedNameSpecifierToType(NNS);
        !QualifierType.isNull()) {
      auto Decls =
          resolveDependentMember(QualifierType, ME->getMember(), NoFilter);
      if (!Decls.empty())
        return Decls;
    }

    // Do not proceed to try resolving the member in the expression's base type
    // without regard to the qualifier, as that could produce incorrect results.
    // For example, `void foo() { this->Base::foo(); }` shouldn't resolve to
    // foo() itself!
    return {};
  }

  // Try resolving the member inside the expression's base type.
  Expr *Base = ME->isImplicitAccess() ? nullptr : ME->getBase();
  QualType BaseType = ME->getBaseType();
  BaseType = simplifyType(BaseType, Base, ME->isArrow());
  return resolveDependentMember(BaseType, ME->getMember(), NoFilter);
}

FoundDecls
HeuristicResolverImpl::resolveDeclRefExpr(const DependentScopeDeclRefExpr *RE) {
  QualType Qualifier = resolveNestedNameSpecifierToType(RE->getQualifier());
  Qualifier = simplifyType(Qualifier, nullptr, /*UnwrapPointer=*/false);
  return resolveDependentMember(Qualifier, RE->getDeclName(), StaticFilter);
}

QualType HeuristicResolverImpl::resolveTypeOfCallExpr(const CallExpr *CE) {
  // resolveExprToType(CE->getCallee()) would bail in the case of multiple
  // overloads, as it can't produce a single type for them. We can be more
  // permissive here, and allow multiple overloads with a common return type.
  FoundDecls CalleeDecls;
  for (const FoundDecl &FD : resolveExprToDecls(CE->getCallee())) {
    // The callee may be re-exported from a dependent base class by a using
    // declaration, e.g. libstdc++'s `vector` has `using _Base::get_allocator;`.
    // Such a declaration has no function type of its own, so replace it with
    // what it names. That may be an overload set, but a conflicting return type
    // within it is handled below just as it is between two distinct callee
    // declarations, so simply flatten it in. Only one level is looked through;
    // a using declaration naming another one is not resolved.
    if (const auto *UUVD = dyn_cast<UnresolvedUsingValueDecl>(FD.Decl)) {
      auto Underlying = resolveUsingValueDecl(UUVD, FD.Owner);
      CalleeDecls.insert(CalleeDecls.end(), Underlying.begin(),
                         Underlying.end());
      continue;
    }
    CalleeDecls.push_back(FD);
  }

  QualType CommonReturnType;
  for (const FoundDecl &CalleeDecl : CalleeDecls) {
    QualType CalleeType = resolveDeclToType(CalleeDecl);
    if (CalleeType.isNull())
      continue;
    // resolveDeclToType() substitutes template arguments into the type of a
    // function pointer, but leaves a function type to us.
    bool IsFunction = CalleeType->isFunctionType();
    if (const auto *FnTypePtr = CalleeType->getAs<PointerType>())
      CalleeType = FnTypePtr->getPointeeType();
    if (const FunctionType *FnType = CalleeType->getAs<FunctionType>()) {
      QualType ReturnType = FnType->getReturnType();
      if (IsFunction) {
        if (QualType Substituted =
                substituteOwnerArguments(ReturnType, CalleeDecl.Owner);
            !Substituted.isNull())
          ReturnType = Substituted;
      }
      ReturnType = simplifyType(ReturnType, nullptr, false);
      if (!CommonReturnType.isNull() && CommonReturnType != ReturnType) {
        return {}; // conflicting return types
      }
      CommonReturnType = ReturnType;
    }
  }
  return CommonReturnType;
}

FoundDecls HeuristicResolverImpl::resolveCalleeOfCallExpr(const CallExpr *CE) {
  if (const auto *ND = dyn_cast_or_null<NamedDecl>(CE->getCalleeDecl())) {
    return {{ND, QualType()}};
  }

  return resolveExprToDecls(CE->getCallee());
}

FoundDecls HeuristicResolverImpl::resolveUsingValueDecl(
    const UnresolvedUsingValueDecl *UUVD, QualType Owner) {
  NestedNameSpecifier Qualifier = UUVD->getQualifier();
  if (Qualifier.getKind() != NestedNameSpecifier::Kind::Type)
    return {};
  // The qualifier is written in terms of the template parameters of the class
  // containing the using-declaration.
  QualType QualifierType(Qualifier.getAsType(), 0);
  if (QualType Substituted = substituteOwnerArguments(QualifierType, Owner);
      !Substituted.isNull())
    QualifierType = Substituted;
  return resolveDependentMember(QualifierType, UUVD->getNameInfo().getName(),
                                ValueFilter);
}

FoundDecls
HeuristicResolverImpl::resolveDependentNameType(const DependentNameType *DNT) {
  // Use the canonical type, so that differently sugared spellings of the same
  // dependent name are recognized as such.
  const auto *CanonicalDNT =
      cast<DependentNameType>(DNT->getCanonicalTypeInternal().getTypePtr());
  if (auto [_, inserted] = SeenDependentNameTypes.insert(CanonicalDNT);
      !inserted)
    return {};
  if (DependentNameTypeDepth >= 16)
    return {};
  llvm::SaveAndRestore Depth(DependentNameTypeDepth,
                             DependentNameTypeDepth + 1);
  return resolveDependentMember(
      resolveNestedNameSpecifierToType(DNT->getQualifier()),
      DNT->getIdentifier(), TypeFilter);
}

FoundDecls HeuristicResolverImpl::resolveTemplateSpecializationType(
    const TemplateSpecializationType *TST) {
  if (TST->getTemplateName().getKind() == TemplateName::DependentTemplate) {
    const DependentTemplateStorage &DTN =
        *TST->getTemplateName().getAsDependentTemplateName();
    return resolveDependentMember(
        resolveNestedNameSpecifierToType(DTN.getQualifier()),
        DTN.getName().getIdentifier(), TemplateFilter);
  }
  return {};
}

FoundDecls HeuristicResolverImpl::resolveExprToDecls(const Expr *E) {
  if (const auto *ME = dyn_cast<CXXDependentScopeMemberExpr>(E)) {
    return resolveMemberExpr(ME);
  }
  if (const auto *RE = dyn_cast<DependentScopeDeclRefExpr>(E)) {
    return resolveDeclRefExpr(RE);
  }
  if (const auto *OE = dyn_cast<OverloadExpr>(E)) {
    FoundDecls Result;
    for (const NamedDecl *D : OE->decls())
      Result.push_back({D, QualType()});
    return Result;
  }
  if (const auto *CE = dyn_cast<CallExpr>(E)) {
    QualType T = resolveTypeOfCallExpr(CE);
    if (const auto *D = resolveTypeToTagDecl(T)) {
      return {{D, QualType()}};
    }
    return {};
  }
  if (const auto *ME = dyn_cast<MemberExpr>(E))
    return {{ME->getMemberDecl(), QualType()}};
  if (const auto *DRE = dyn_cast<DeclRefExpr>(E))
    return {{DRE->getDecl(), QualType()}};

  return {};
}

QualType HeuristicResolverImpl::resolveExprToType(const Expr *E) {
  // resolveExprToDecls on a CallExpr only succeeds if the return type is
  // a TagDecl, but we may want the type of a call in other cases as well.
  // (FIXME: There are probably other cases where we can do something more
  // flexible than resoveExprToDecls + resolveDeclsToType, e.g. in the case
  // of OverloadExpr we can probably accept overloads with a common type).
  if (const auto *CE = dyn_cast<CallExpr>(E)) {
    if (QualType Resolved = resolveTypeOfCallExpr(CE); !Resolved.isNull())
      return Resolved;

    // Don't proceed to try resolveExprToDecls(), it would just call
    // resolveTypeOfCallExpr() again.
    return E->getType();
  }

  // Similarly, unwrapping a unary dereference operation does not work via
  // resolveExprToDecls.
  if (const auto *UO = dyn_cast<UnaryOperator>(E->IgnoreParenCasts())) {
    if (UO->getOpcode() == UnaryOperatorKind::UO_Deref) {
      if (auto Pointee = getPointeeType(resolveExprToType(UO->getSubExpr()));
          !Pointee.isNull()) {
        return Pointee;
      }
    }
  }

  FoundDecls Decls = resolveExprToDecls(E);
  if (!Decls.empty())
    return resolveDeclsToType(Decls);

  return E->getType();
}

QualType HeuristicResolverImpl::resolveNestedNameSpecifierToType(
    NestedNameSpecifier NNS) {
  // The purpose of this function is to handle the dependent (Kind ==
  // Identifier) case, but we need to recurse on the prefix because
  // that may be dependent as well, so for convenience handle
  // the TypeSpec cases too.
  switch (NNS.getKind()) {
  case NestedNameSpecifier::Kind::Type: {
    const auto *T = NNS.getAsType();
    // FIXME: Should this handle the DependentTemplateSpecializationType as
    // well?
    if (const auto *DTN = dyn_cast<DependentNameType>(T))
      return resolveDeclsToType(resolveDependentMember(
          resolveNestedNameSpecifierToType(DTN->getQualifier()),
          DTN->getIdentifier(), TypeFilter));
    return QualType(T, 0);
  }
  default:
    break;
  }
  return QualType();
}

bool isOrdinaryMember(const NamedDecl *ND) {
  return ND->isInIdentifierNamespace(Decl::IDNS_Ordinary | Decl::IDNS_Tag |
                                     Decl::IDNS_Member);
}

// Look `Name` up in the base classes of `RD`, which is named by `Owner`,
// depth-first. Add the declarations found in the first base class that has any
// ordinary members of that name to `Results`, and return whether there was one.
// This is similar to CXXRecordDecl::lookupInBases(), except that the template
// arguments of each class are substituted into the base-specifiers written in
// it, so that the template arguments of each base class are known as well.
// `Visiting` holds the classes on the path from the class lookup started in to
// `RD`, to guard against cycles.
bool HeuristicResolverImpl::lookupInDependentBases(
    const CXXRecordDecl *RD, QualType Owner, DeclarationName Name,
    llvm::function_ref<bool(const NamedDecl *ND)> Filter, FoundDecls &Results,
    llvm::SmallPtrSetImpl<const CXXRecordDecl *> &Visiting) {
  for (const CXXBaseSpecifier &Base : RD->bases()) {
    QualType BaseType = Base.getType();
    // If substitution is not possible, the base class can still be looked into,
    // but its template arguments are unknown.
    QualType Substituted = substituteOwnerArguments(BaseType, Owner);
    if (!Substituted.isNull())
      BaseType = Substituted;
    QualType BaseNamed;
    auto *BaseRD = dyn_cast_if_present<CXXRecordDecl>(
        resolveTypeToTagDecl(BaseType, &BaseNamed));
    if (!BaseRD || !BaseRD->hasDefinition())
      continue;
    BaseRD = BaseRD->getDefinition();
    if (!Visiting.insert(BaseRD).second)
      continue;
    QualType BaseOwner = Substituted.isNull() ? QualType() : BaseNamed;

    bool Found = false;
    for (const NamedDecl *ND : BaseRD->lookup(Name)) {
      if (!isOrdinaryMember(ND))
        continue;
      Found = true;
      if (Filter(ND))
        Results.push_back({ND, BaseOwner});
    }
    if (!Found)
      Found = lookupInDependentBases(BaseRD, BaseOwner, Name, Filter, Results,
                                     Visiting);
    Visiting.erase(BaseRD);
    if (Found)
      return true;
  }
  return false;
}

FoundDecls HeuristicResolverImpl::lookupDependentName(
    CXXRecordDecl *RD, QualType Owner, DeclarationName Name,
    llvm::function_ref<bool(const NamedDecl *ND)> Filter) {
  FoundDecls Results;

  // Lookup in the class.
  bool AnyOrdinaryMembers = false;
  for (const NamedDecl *ND : RD->lookup(Name)) {
    if (isOrdinaryMember(ND))
      AnyOrdinaryMembers = true;
    if (Filter(ND))
      Results.push_back({ND, Owner});
  }
  if (AnyOrdinaryMembers)
    return Results;

  // Perform lookup into our base classes.
  llvm::SmallPtrSet<const CXXRecordDecl *, 4> Visiting;
  Visiting.insert(RD);
  lookupInDependentBases(RD, Owner, Name, Filter, Results, Visiting);
  return Results;
}

FoundDecls HeuristicResolverImpl::resolveDependentMember(
    QualType QT, DeclarationName Name,
    llvm::function_ref<bool(const NamedDecl *ND)> Filter) {
  QualType Owner;
  TagDecl *TD = resolveTypeToTagDecl(QT, &Owner);
  if (!TD)
    return {};
  if (auto *ED = dyn_cast<EnumDecl>(TD)) {
    FoundDecls Result;
    for (const NamedDecl *D : ED->lookup(Name))
      Result.push_back({D, QualType()});
    return Result;
  }
  if (auto *RD = dyn_cast<CXXRecordDecl>(TD)) {
    if (!RD->hasDefinition())
      return {};
    RD = RD->getDefinition();
    return lookupDependentName(RD, Owner, Name, [&](const NamedDecl *ND) {
      if (!Filter(ND))
        return false;
      if (const auto *MD = dyn_cast<CXXMethodDecl>(ND)) {
        return !MD->isInstance() ||
               MD->getMethodQualifiers().compatiblyIncludes(QT.getQualifiers(),
                                                            Ctx);
      }
      return true;
    });
  }
  return {};
}

FunctionProtoTypeLoc
HeuristicResolverImpl::getFunctionProtoTypeLoc(const Expr *Fn) {
  TypeLoc Target;
  const Expr *NakedFn = Fn->IgnoreParenCasts();
  if (const auto *T = NakedFn->getType().getTypePtr()->getAs<TypedefType>()) {
    Target = T->getDecl()->getTypeSourceInfo()->getTypeLoc();
  } else if (const auto *DR = dyn_cast<DeclRefExpr>(NakedFn)) {
    const auto *D = DR->getDecl();
    if (const auto *const VD = dyn_cast<VarDecl>(D)) {
      Target = VD->getTypeSourceInfo()->getTypeLoc();
    }
  } else if (const auto *ME = dyn_cast<MemberExpr>(NakedFn)) {
    const auto *MD = ME->getMemberDecl();
    if (const auto *FD = dyn_cast<FieldDecl>(MD)) {
      Target = FD->getTypeSourceInfo()->getTypeLoc();
    }
  }

  if (!Target)
    return {};

  // Unwrap types that may be wrapping the function type
  while (true) {
    if (auto P = Target.getAs<PointerTypeLoc>()) {
      Target = P.getPointeeLoc();
      continue;
    }
    if (auto A = Target.getAs<AttributedTypeLoc>()) {
      Target = A.getModifiedLoc();
      continue;
    }
    if (auto P = Target.getAs<ParenTypeLoc>()) {
      Target = P.getInnerLoc();
      continue;
    }
    break;
  }

  if (auto F = Target.getAs<FunctionProtoTypeLoc>()) {
    // In some edge cases the AST can contain a "trivial" FunctionProtoTypeLoc
    // which has null parameters. Avoid these as they don't contain useful
    // information.
    if (!llvm::is_contained(F.getParams(), nullptr))
      return F;
  }

  return {};
}

} // namespace

std::vector<const NamedDecl *> HeuristicResolver::resolveMemberExpr(
    const CXXDependentScopeMemberExpr *ME) const {
  return stripOwners(HeuristicResolverImpl(Ctx, S).resolveMemberExpr(ME));
}
std::vector<const NamedDecl *> HeuristicResolver::resolveDeclRefExpr(
    const DependentScopeDeclRefExpr *RE) const {
  return stripOwners(HeuristicResolverImpl(Ctx, S).resolveDeclRefExpr(RE));
}
std::vector<const NamedDecl *>
HeuristicResolver::resolveCalleeOfCallExpr(const CallExpr *CE) const {
  return stripOwners(HeuristicResolverImpl(Ctx, S).resolveCalleeOfCallExpr(CE));
}
std::vector<const NamedDecl *> HeuristicResolver::resolveUsingValueDecl(
    const UnresolvedUsingValueDecl *UUVD) const {
  return stripOwners(HeuristicResolverImpl(Ctx, S).resolveUsingValueDecl(UUVD));
}
std::vector<const NamedDecl *> HeuristicResolver::resolveDependentNameType(
    const DependentNameType *DNT) const {
  return stripOwners(
      HeuristicResolverImpl(Ctx, S).resolveDependentNameType(DNT));
}
std::vector<const NamedDecl *>
HeuristicResolver::resolveTemplateSpecializationType(
    const TemplateSpecializationType *TST) const {
  return stripOwners(
      HeuristicResolverImpl(Ctx, S).resolveTemplateSpecializationType(TST));
}
QualType HeuristicResolver::resolveNestedNameSpecifierToType(
    NestedNameSpecifier NNS) const {
  return HeuristicResolverImpl(Ctx, S).resolveNestedNameSpecifierToType(NNS);
}
std::vector<const NamedDecl *> HeuristicResolver::lookupDependentName(
    CXXRecordDecl *RD, DeclarationName Name,
    llvm::function_ref<bool(const NamedDecl *ND)> Filter) {
  return stripOwners(HeuristicResolverImpl(Ctx, S).lookupDependentName(
      RD, QualType(), Name, Filter));
}
const QualType HeuristicResolver::getPointeeType(QualType T) const {
  return HeuristicResolverImpl(Ctx, S).getPointeeType(T);
}
TagDecl *HeuristicResolver::resolveTypeToTagDecl(QualType T) const {
  return HeuristicResolverImpl(Ctx, S).resolveTypeToTagDecl(T);
}
QualType HeuristicResolver::simplifyType(QualType Type, const Expr *E,
                                         bool UnwrapPointer) {
  return HeuristicResolverImpl(Ctx, S).simplifyType(Type, E, UnwrapPointer);
}
QualType HeuristicResolver::resolveExprToType(const Expr *E) const {
  return HeuristicResolverImpl(Ctx, S).resolveExprToType(E);
}
FunctionProtoTypeLoc
HeuristicResolver::getFunctionProtoTypeLoc(const Expr *Fn) const {
  return HeuristicResolverImpl(Ctx, S).getFunctionProtoTypeLoc(Fn);
}

} // namespace clang
