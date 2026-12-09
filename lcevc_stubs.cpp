/* C++ translation unit of the filter: LCEVCdec's API and pipelines are C++,
 * so the module is linked as C++ (libc++, libc++abi) because of this file.
 * It also defines what mm_solver_1.0.8 does not export. */

#include <stdlib.h>
#include <malloc.h>

extern "C" {

/* LCEVCdec's allocator (src/common/src/memory_malloc.c) uses aligned_alloc
 * on platforms other than Windows, Android and Apple; the solver exports
 * memalign, whose blocks free() releases just the same. */
void *aligned_alloc(size_t alignment, size_t size)
{
	return memalign(alignment, size);
}

/* LCEVCdec throws nothing itself, but libc++ does (std::vector growth,
 * operator new failing). No solver exports __cxa_throw: such an exception ends
 * the module here instead, as in libcharls and libape. */
void __cxa_throw(void *thrown_exception, void *tinfo, void (*dest)(void *))
{
	(void)thrown_exception;
	(void)tinfo;
	(void)dest;
	abort();
}

}
