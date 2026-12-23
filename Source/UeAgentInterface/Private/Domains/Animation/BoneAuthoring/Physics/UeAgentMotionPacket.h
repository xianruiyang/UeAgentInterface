#pragma once
#include "HAL/PlatformMisc.h"
#include "Math/VectorRegister.h"

#if PLATFORM_WINDOWS && PLATFORM_CPU_X86_FAMILY && defined(_MSC_VER) && !defined(__clang__)
#include <immintrin.h>
#define UAI_DYNAMIC_AVX2 1
#else
#define UAI_DYNAMIC_AVX2 0
#endif

namespace UE::UAI::BoneAuthoring::Dynamics
{
// A packet represents independent outputs. In particular no kernel
// can contract a multiply with an add or reorder a horizontal sum.
struct FNativePacket
{
	using V=VectorRegister4Double;
	static FORCEINLINE V Read(const double* P) { return VectorLoad(P); }
	static FORCEINLINE V All(double X) { return VectorSetDouble1(X); }
	static FORCEINLINE V Sub(V X,V Y) { return VectorSubtract(X,Y); }
	static FORCEINLINE V Add(V X,V Y) { return VectorAdd(X,Y); }
	static FORCEINLINE V Mul(V X,V Y) { return VectorMultiply(X,Y); }
	static FORCEINLINE void Write(V X,double* P) { VectorStore(X,P); }
};

#if UAI_DYNAMIC_AVX2
struct FWidePacket
{
	using V=__m256d;
	static bool Supported()
	{
		static const bool Enabled=FPlatformMisc::HasAVX2InstructionSupport();
		return Enabled;
	}
	static FORCEINLINE V Read(const double* P) { return _mm256_loadu_pd(P); }
	static FORCEINLINE V All(double X) { return _mm256_set1_pd(X); }
	static FORCEINLINE V Sub(V X,V Y) { return _mm256_sub_pd(X,Y); }
	static FORCEINLINE V Add(V X,V Y) { return _mm256_add_pd(X,Y); }
	static FORCEINLINE V Mul(V X,V Y) { return _mm256_mul_pd(X,Y); }
	static FORCEINLINE void Write(V X,double* P) { _mm256_storeu_pd(P,X); }
};
#endif
}
