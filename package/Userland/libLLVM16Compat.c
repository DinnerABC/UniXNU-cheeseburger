// SPDX-License-Identifier: GPL-2.0-only
// iOS 16.7.16 (20H392) /usr/lib/libLLVM.dylib compatibility shim.
//
// QcomGPUCompiler.dylib imports 220 _LLVM* C-API symbols; 205 exist in
// 20H392's /usr/lib/libLLVM.dylib (which is re-exported wholesale via
// LC_REEXPORT_DYLIB) and 15 newer LLVM C-API helpers are provided here.
#include <ctype.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct LLVMOpaqueValue *LLVMValueRef;
typedef struct LLVMOpaqueType *LLVMTypeRef;
typedef struct LLVMOpaqueBuilder *LLVMBuilderRef;
typedef struct LLVMOpaqueModule *LLVMModuleRef;
typedef struct LLVMOpaqueTargetMachine *LLVMTargetMachineRef;
typedef struct LLVMOpaquePassBuilderOptions *LLVMPassBuilderOptionsRef;
typedef struct LLVMOpaqueError *LLVMErrorRef;

// Symbols imported from /usr/lib/libLLVM.dylib (all verified in 20H392).
extern LLVMValueRef LLVMBuildCall(LLVMBuilderRef B, LLVMValueRef Fn,
                                  LLVMValueRef *Args, unsigned NumArgs,
                                  const char *Name);
extern LLVMValueRef LLVMBuildGEP(LLVMBuilderRef B, LLVMValueRef Pointer,
                                 LLVMValueRef *Indices, unsigned NumIndices,
                                 const char *Name);
extern LLVMValueRef LLVMBuildLoad(LLVMBuilderRef B, LLVMValueRef PointerVal,
                                  const char *Name);
extern LLVMTypeRef LLVMTypeOf(LLVMValueRef Val);
extern LLVMTypeRef LLVMGetElementType(LLVMTypeRef Ty);
extern LLVMValueRef LLVMGetOperand(LLVMValueRef Val, unsigned Index);
extern LLVMValueRef LLVMGetCalledValue(LLVMValueRef Instr);
extern LLVMValueRef LLVMGetUndef(LLVMTypeRef Ty);
extern char *LLVMPrintValueToString(LLVMValueRef Val);
extern void LLVMDisposeMessage(char *Message);

#define EXPORT __attribute__((visibility("default")))

EXPORT LLVMValueRef LLVMBuildCall2(LLVMBuilderRef B, LLVMTypeRef Ty,
                                   LLVMValueRef Fn, LLVMValueRef *Args,
                                   unsigned NumArgs, const char *Name) {
    (void)Ty;
    return LLVMBuildCall(B, Fn, Args, NumArgs, Name);
}

EXPORT LLVMValueRef LLVMBuildGEP2(LLVMBuilderRef B, LLVMTypeRef Ty,
                                  LLVMValueRef Pointer, LLVMValueRef *Indices,
                                  unsigned NumIndices, const char *Name) {
    (void)Ty;
    return LLVMBuildGEP(B, Pointer, Indices, NumIndices, Name);
}

EXPORT LLVMValueRef LLVMBuildLoad2(LLVMBuilderRef B, LLVMTypeRef Ty,
                                   LLVMValueRef PointerVal, const char *Name) {
    (void)Ty;
    return LLVMBuildLoad(B, PointerVal, Name);
}

EXPORT LLVMTypeRef LLVMGlobalGetValueType(LLVMValueRef Global) {
    if (!Global) return NULL;
    LLVMTypeRef ptrTy = LLVMTypeOf(Global);
    return ptrTy ? LLVMGetElementType(ptrTy) : NULL;
}

EXPORT LLVMTypeRef LLVMGetGEPSourceElementType(LLVMValueRef GEP) {
    if (!GEP) return NULL;
    LLVMValueRef base = LLVMGetOperand(GEP, 0);
    if (!base) return NULL;
    LLVMTypeRef ptrTy = LLVMTypeOf(base);
    return ptrTy ? LLVMGetElementType(ptrTy) : NULL;
}

EXPORT LLVMTypeRef LLVMGetCalledFunctionType(LLVMValueRef C) {
    if (!C) return NULL;
    LLVMValueRef callee = LLVMGetCalledValue(C);
    if (!callee) return NULL;
    LLVMTypeRef ptrTy = LLVMTypeOf(callee);
    return ptrTy ? LLVMGetElementType(ptrTy) : NULL;
}

EXPORT LLVMValueRef LLVMGetPoison(LLVMTypeRef Ty) {
    return LLVMGetUndef(Ty);
}

EXPORT int LLVMIsPoison(LLVMValueRef Val) {
    (void)Val;
    return 0;
}

EXPORT LLVMPassBuilderOptionsRef LLVMCreatePassBuilderOptions(void) {
    return (LLVMPassBuilderOptionsRef)calloc(1, 16);
}

EXPORT void LLVMDisposePassBuilderOptions(LLVMPassBuilderOptionsRef Options) {
    free(Options);
}

EXPORT LLVMErrorRef LLVMRunPasses(LLVMModuleRef M, const char *Passes,
                                  LLVMTargetMachineRef TM,
                                  LLVMPassBuilderOptionsRef Options) {
    (void)M;
    (void)Passes;
    (void)TM;
    (void)Options;
    // Return LLVMErrorSuccess (NULL): NIR lowering runs its own full
    // optimization pipeline downstream of AIRSpecialization.
    return NULL;
}

EXPORT char *LLVMGetErrorMessage(LLVMErrorRef Err) {
    if (!Err) return strdup("");
    return strdup((const char *)Err);
}

EXPORT void LLVMDisposeErrorMessage(char *ErrMsg) {
    free(ErrMsg);
}

EXPORT int LLVMGetAtomicRMWBinOp(LLVMValueRef AtomicRMWInst) {
    if (!AtomicRMWInst) return 0;
    char *ir = LLVMPrintValueToString(AtomicRMWInst);
    if (!ir) return 0;
    int result = 0;
    const char *p = strstr(ir, "atomicrmw ");
    if (p) {
        p += 10;
        while (*p == ' ' || *p == '\t') ++p;
        if (strncmp(p, "volatile ", 9) == 0) {
            p += 9;
            while (*p == ' ' || *p == '\t') ++p;
        }
        static const struct { const char *name; int op; } kOps[] = {
            {"xchg", 0}, {"add", 1}, {"sub", 2}, {"and", 3}, {"nand", 4},
            {"or", 5}, {"xor", 6}, {"max", 7}, {"min", 8}, {"umax", 9},
            {"umin", 10}, {"fadd", 11}, {"fsub", 12}, {"fmax", 13}, {"fmin", 14},
        };
        for (size_t i = 0; i < sizeof(kOps) / sizeof(kOps[0]); ++i) {
            size_t len = strlen(kOps[i].name);
            if (strncmp(p, kOps[i].name, len) == 0 &&
                (p[len] == ' ' || p[len] == '\t' || p[len] == '\0')) {
                result = kOps[i].op;
                break;
            }
        }
    }
    LLVMDisposeMessage(ir);
    return result;
}

EXPORT int LLVMGetMaskValue(LLVMValueRef ShuffleVectorInst, unsigned Elt) {
    if (!ShuffleVectorInst) return -1;
    char *ir = LLVMPrintValueToString(ShuffleVectorInst);
    if (!ir) return -1;
    int result = -1;
    const char *p = strstr(ir, "shufflevector ");
    if (p) {
        // Locate the mask type "<M x i32>" by finding the last "i32>" before metadata.
        const char *meta = strstr(p, ", !");
        const char *end = meta ? meta : (p + strlen(p));
        const char *maskTypeEnd = NULL;
        for (const char *scan = p; scan + 4 <= end; ++scan) {
            if (strncmp(scan, "i32>", 4) == 0) maskTypeEnd = scan + 4;
        }
        if (maskTypeEnd) {
            const char *m = maskTypeEnd;
            while (m < end && (*m == ' ' || *m == '\t')) ++m;
            if (strncmp(m, "zeroinitializer", 15) == 0) {
                result = 0;
            } else if (strncmp(m, "undef", 5) == 0 || strncmp(m, "poison", 6) == 0) {
                result = -1;
            } else if (*m == '<') {
                ++m;
                unsigned idx = 0;
                while (m < end && *m != '>') {
                    while (m < end && (*m == ' ' || *m == '\t' || *m == ',')) ++m;
                    if (m >= end || *m == '>') break;
                    // Skip element type token (e.g. "i32 ")
                    if (strncmp(m, "i32", 3) == 0 && (m[3] == ' ' || m[3] == '\t')) {
                        m += 3;
                        while (m < end && (*m == ' ' || *m == '\t')) ++m;
                    }
                    if (idx == Elt) {
                        if (strncmp(m, "undef", 5) == 0 || strncmp(m, "poison", 6) == 0) {
                            result = -1;
                        } else {
                            result = (int)strtol(m, NULL, 10);
                        }
                        break;
                    }
                    while (m < end && *m != ',' && *m != '>') ++m;
                    ++idx;
                }
            }
        }
    }
    LLVMDisposeMessage(ir);
    return result;
}
