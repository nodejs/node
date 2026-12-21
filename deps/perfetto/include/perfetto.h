// Wrapper around the Perfetto SDK header. <winerror.h> defines SEVERITY_ERROR
// as a macro, which conflicts with an enumerator of the same name in the SDK.

#ifndef DEPS_PERFETTO_INCLUDE_PERFETTO_H_
#define DEPS_PERFETTO_INCLUDE_PERFETTO_H_

#ifdef SEVERITY_ERROR
#pragma push_macro("SEVERITY_ERROR")
#undef SEVERITY_ERROR
#include "../sdk/perfetto.h"
#pragma pop_macro("SEVERITY_ERROR")
#else
#include "../sdk/perfetto.h"
#endif // SEVERITY_ERROR

#endif  // DEPS_PERFETTO_INCLUDE_PERFETTO_H_
