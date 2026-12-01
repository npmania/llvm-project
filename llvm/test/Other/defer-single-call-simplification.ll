; RUN: opt < %s -passes='default<O2>' -disable-output -debug-pass-manager=verbose 2>&1 | FileCheck %s --implicit-check-not='BDCEPass on wrapper_lml'
; RUN: opt < %s -passes='default<O2>' -cgscc-defer-single-call-simplification=false -disable-output -debug-pass-manager=verbose 2>&1 | FileCheck %s --check-prefix=OFF

; BDCEPass runs once in the function simplification pipeline, so we use it to
; observe when CGSCC runs or defers function simplification.

; Multi-BB LML callees still run CGSCC simplification, clearing their
; unsimplified-CFG state so a 1-BB LML wrapper that inlines them still defers.
; Single-call internal functions are not deferred.
; Deferred wrappers that survive CGSCC (e.g. non-inlinable fallback_lml) are
; simplified post-CGSCC by DeferredFunctionSimplificationPass.
; CHECK: Running pass: ModuleInlinerWrapperPass on [module]
; CHECK: Running pass: BDCEPass on callee_multibb
; CHECK-NOT: Running pass: BDCEPass on wrapper_lml
; CHECK-NOT: Running pass: BDCEPass on fallback_lml
; CHECK: Running pass: BDCEPass on leaf_internal
; CHECK: Running pass: BDCEPass on caller
; CHECK: Running pass: DeferredFunctionSimplificationPass on [module]
; CHECK-NOT: Running pass: BDCEPass on wrapper_lml
; CHECK: Running pass: BDCEPass on fallback_lml
; CHECK: Invalidating analysis: DeferredSimplificationAnalysis on [module]

; Disabling the option restores CGSCC simplification on the wrappers.
; OFF: Running pass: ModuleInlinerWrapperPass on [module]
; OFF: Running pass: BDCEPass on wrapper_lml
; OFF: Running pass: BDCEPass on fallback_lml
; OFF: Running pass: DeferredFunctionSimplificationPass on [module]
; OFF-NOT: Running pass: BDCEPass
; OFF: Invalidating analysis: DeferredSimplificationAnalysis on [module]

declare void @ext1(i32)
declare void @ext2(i32)
declare void @rt() returns_twice

define linkonce_odr void @callee_multibb(i1 %c, i32 %x) likely_module_local {
entry:
  br i1 %c, label %t, label %f

t:
  call void @ext1(i32 %x)
  br label %exit

f:
  call void @ext2(i32 %x)
  br label %exit

exit:
  ret void
}

define linkonce_odr void @wrapper_lml(i1 %c, i32 %x) likely_module_local {
entry:
  call void @callee_multibb(i1 %c, i32 %x)
  ret void
}

define linkonce_odr void @fallback_lml(i32 %x) likely_module_local {
entry:
  call void @rt()
  call void @ext1(i32 %x)
  ret void
}

define internal void @leaf_internal(i32 %x) {
entry:
  call void @ext1(i32 %x)
  ret void
}

define void @caller(i1 %c, i32 %x) {
entry:
  call void @wrapper_lml(i1 %c, i32 %x)
  call void @fallback_lml(i32 %x)
  call void @leaf_internal(i32 %x)
  ret void
}
