; RUN: opt < %s -passes='default<O2>' -disable-output -debug-pass-manager=verbose 2>&1 | FileCheck %s
; RUN: opt < %s -passes='default<O2>' -cgscc-defer-single-call-simplification=false -disable-output -debug-pass-manager=verbose 2>&1 | FileCheck %s --check-prefix=OFF

; BDCEPass runs once in the function simplification pipeline, so we use it to
; observe when CGSCC runs or defers function simplification.

; Loop-free single-call local and likely_module_local callees/wrappers defer
; CGSCC simplification and are simplified after being inlined into their caller.
; Loop-bearing callees run CGSCC simplification immediately.
; Deferred wrappers that survive CGSCC (e.g. non-inlinable fallback_lml) are
; simplified post-CGSCC by DeferredFunctionSimplificationPass.
; CHECK: Running pass: ModuleInlinerWrapperPass on [module]
; CHECK: Running pass: BDCEPass on callee_with_loop
; CHECK-NOT: Running pass: BDCEPass on callee_multibb_lml
; CHECK-NOT: Running pass: BDCEPass on callee_internal_loopfree
; CHECK-NOT: Running pass: BDCEPass on wrapper_lml
; CHECK-NOT: Running pass: BDCEPass on fallback_lml
; CHECK: Running pass: BDCEPass on caller
; CHECK: Running pass: DeferredFunctionSimplificationPass on [module]
; CHECK-NOT: Running pass: BDCEPass on callee_multibb_lml
; CHECK-NOT: Running pass: BDCEPass on callee_internal_loopfree
; CHECK-NOT: Running pass: BDCEPass on wrapper_lml
; CHECK: Running pass: BDCEPass on fallback_lml
; CHECK: Invalidating analysis: DeferredSimplificationAnalysis on [module]

; Disabling the option restores CGSCC simplification on the deferred functions.
; OFF: Running pass: ModuleInlinerWrapperPass on [module]
; OFF-DAG: Running pass: BDCEPass on callee_multibb_lml
; OFF-DAG: Running pass: BDCEPass on callee_internal_loopfree
; OFF-DAG: Running pass: BDCEPass on callee_with_loop
; OFF-DAG: Running pass: BDCEPass on wrapper_lml
; OFF-DAG: Running pass: BDCEPass on fallback_lml
; OFF: Running pass: DeferredFunctionSimplificationPass on [module]
; OFF-NOT: Running pass: BDCEPass
; OFF: Invalidating analysis: DeferredSimplificationAnalysis on [module]

declare void @ext1(i32)
declare void @ext2(i32)
declare void @rt() returns_twice

define linkonce_odr void @callee_multibb_lml(i1 %c, i32 %x) likely_module_local {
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

define internal void @callee_internal_loopfree(i32 %x) {
entry:
  call void @ext1(i32 %x)
  ret void
}

define linkonce_odr void @callee_with_loop(i32 %n) likely_module_local {
entry:
  br label %loop

loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  call void @ext1(i32 %i)
  %next = add nuw i32 %i, 1
  %cond = icmp ult i32 %next, %n
  br i1 %cond, label %loop, label %exit

exit:
  ret void
}

define linkonce_odr void @wrapper_lml(i1 %c, i32 %x) likely_module_local {
entry:
  call void @callee_multibb_lml(i1 %c, i32 %x)
  ret void
}

define linkonce_odr void @fallback_lml(i32 %x) likely_module_local {
entry:
  call void @rt()
  call void @ext1(i32 %x)
  ret void
}

define void @caller(i1 %c, i32 %x, i32 %n) {
entry:
  call void @wrapper_lml(i1 %c, i32 %x)
  call void @callee_internal_loopfree(i32 %x)
  call void @callee_with_loop(i32 %n)
  call void @fallback_lml(i32 %x)
  ret void
}
