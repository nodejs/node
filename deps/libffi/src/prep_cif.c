/* -----------------------------------------------------------------------
   prep_cif.c - Copyright (c) 2011, 2012, 2021, 2025, 2026  Anthony Green
                Copyright (c) 1996, 1998, 2007  Red Hat, Inc.
                Copyright (c) 2022 Oracle and/or its affiliates.

   Permission is hereby granted, free of charge, to any person obtaining
   a copy of this software and associated documentation files (the
   ``Software''), to deal in the Software without restriction, including
   without limitation the rights to use, copy, modify, merge, publish,
   distribute, sublicense, and/or sell copies of the Software, and to
   permit persons to whom the Software is furnished to do so, subject to
   the following conditions:

   The above copyright notice and this permission notice shall be included
   in all copies or substantial portions of the Software.

   THE SOFTWARE IS PROVIDED ``AS IS'', WITHOUT WARRANTY OF ANY KIND,
   EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
   MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
   NONINFRINGEMENT.  IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
   HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
   WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
   DEALINGS IN THE SOFTWARE.
   ----------------------------------------------------------------------- */

#include <ffi.h>
#include <ffi_common.h>
#include <stdlib.h>
#include <string.h>

/* Round up to FFI_SIZEOF_ARG. */

#define STACK_ARG_SIZE(x) FFI_ALIGN(x, FFI_SIZEOF_ARG)

/* STACK_ARG_SIZE, ffi_raw_size and the raw API size their buffers in
   FFI_SIZEOF_ARG units, while the ports and ffi_ptrarray_to_raw store a
   whole ffi_arg / ffi_raw per slot.  A port whose ffi_arg is wider than
   the LONG_MAX-derived default must define FFI_SIZEOF_ARG itself in its
   ffitarget.h; refuse to build rather than undersize those buffers.  */
typedef char ffi_check_sizeof_arg[sizeof (ffi_raw) == FFI_SIZEOF_ARG ? 1 : -1];

/* Compute the machine-independent layout of a vector (SIMD) type.

   A vector is described exactly like a struct -- arg->elements is a
   NULL-terminated array of pointers -- but every element must point to the
   SAME fundamental scalar type, and the count is the number of lanes.  The
   caller leaves arg->size and arg->alignment as zero; libffi derives them:

     size      = lane_size * lane_count, rounded UP to the next power of two
                 (matching Clang's ext_vector_type storage, e.g. 3 x float
                 -> 16; GCC's vector_size already requires power-of-two totals
                 so the rule is identical there);
     alignment = min(size, 16).

   Only float, double and the fixed-width integer scalars (UINT8..SINT64) are
   valid lane types.  Anything else -- a heterogeneous element list, an
   aggregate lane, long double, or a zero-length vector -- is FFI_BAD_TYPEDEF. */

static ffi_status
initialize_vector (ffi_type *arg)
{
  ffi_type **ptr = arg->elements;
  ffi_type *elem;
  size_t count = 0;
  size_t total, p2;

  if (UNLIKELY (ptr == NULL || *ptr == NULL))
    return FFI_BAD_TYPEDEF;

  elem = *ptr;
  switch (elem->type)
    {
    case FFI_TYPE_FLOAT:
    case FFI_TYPE_DOUBLE:
    case FFI_TYPE_UINT8:
    case FFI_TYPE_SINT8:
    case FFI_TYPE_UINT16:
    case FFI_TYPE_SINT16:
    case FFI_TYPE_UINT32:
    case FFI_TYPE_SINT32:
    case FFI_TYPE_UINT64:
    case FFI_TYPE_SINT64:
      break;
    default:
      return FFI_BAD_TYPEDEF;
    }

  /* Every lane must be the identical scalar type.  */
  for (; *ptr != NULL; ptr++)
    {
      if ((*ptr)->type != elem->type || (*ptr)->size != elem->size)
	return FFI_BAD_TYPEDEF;
      count++;
    }

  if (UNLIKELY (count < 1 || elem->size == 0
		|| elem->size > FFI_MAX_TYPE_SIZE / count))
    return FFI_BAD_TYPEDEF;

  total = elem->size * count;
  for (p2 = 1; p2 < total; p2 <<= 1)
    ;
  if (UNLIKELY (p2 > FFI_MAX_TYPE_SIZE))
    return FFI_BAD_TYPEDEF;

  arg->size = p2;
  arg->alignment = p2 < 16 ? p2 : 16;
  return FFI_OK;
}

/* Perform machine independent initialization of aggregate type
   specifications.  DEPTH counts the enclosing aggregates being laid out
   by the same call.  */

static ffi_status
initialize_aggregate_1 (ffi_type *arg, size_t *offsets, unsigned int depth)
{
  ffi_type **ptr;

  if (UNLIKELY(arg == NULL || arg->elements == NULL))
    return FFI_BAD_TYPEDEF;

  if (UNLIKELY(depth >= FFI_MAX_AGGREGATE_NESTING))
    return FFI_BAD_TYPEDEF;

  if (arg->type == FFI_TYPE_VECTOR)
    return initialize_vector (arg);

  arg->size = 0;
  arg->alignment = 0;

  ptr = &(arg->elements[0]);

  if (UNLIKELY(ptr == 0))
    return FFI_BAD_TYPEDEF;

  while ((*ptr) != NULL)
    {
      if (UNLIKELY(((*ptr)->size == 0)
		    && (initialize_aggregate_1((*ptr), NULL, depth + 1)
			!= FFI_OK)))
	return FFI_BAD_TYPEDEF;

      /* Perform a sanity check on the argument type */
      FFI_ASSERT_VALID_TYPE(*ptr);

      arg->size = FFI_ALIGN(arg->size, (*ptr)->alignment);

      /* Reject a type too large to exist rather than letting the sum
	 wrap or handing the call code a size it cannot allocate.  */
      if (UNLIKELY((*ptr)->size > FFI_MAX_TYPE_SIZE
		   || arg->size > FFI_MAX_TYPE_SIZE - (*ptr)->size))
	return FFI_BAD_TYPEDEF;

      if (offsets)
	*offsets++ = arg->size;
      arg->size += (*ptr)->size;

      arg->alignment = (arg->alignment > (*ptr)->alignment) ?
	arg->alignment : (*ptr)->alignment;

      ptr++;
    }

  /* Structure size includes tail padding.  This is important for
     structures that fit in one register on ABIs like the PowerPC64
     Linux ABI that right justify small structs in a register.
     It's also needed for nested structure layout, for example
     struct A { long a; char b; }; struct B { struct A x; char y; };
     should find y at an offset of 2*sizeof(long) and result in a
     total size of 3*sizeof(long).  */
  arg->size = FFI_ALIGN (arg->size, arg->alignment);

  /* On some targets, the ABI defines that structures have an additional
     alignment beyond the "natural" one based on their elements.  */
#ifdef FFI_AGGREGATE_ALIGNMENT
  if (FFI_AGGREGATE_ALIGNMENT > arg->alignment)
    arg->alignment = FFI_AGGREGATE_ALIGNMENT;
#endif

  if (arg->size == 0 || arg->size > FFI_MAX_TYPE_SIZE)
    return FFI_BAD_TYPEDEF;
  else
    return FFI_OK;
}

static ffi_status
initialize_aggregate (ffi_type *arg, size_t *offsets)
{
  return initialize_aggregate_1 (arg, offsets, 0);
}

/* Recursively test whether TY is, or contains, a vector (SIMD) type.  Ports
   that do not define FFI_TARGET_HAS_VECTOR_TYPE cannot marshal vectors, so
   ffi_prep_cif_core rejects any signature that mentions one (directly or
   nested inside a struct) with FFI_BAD_TYPEDEF rather than aborting.  Ports
   that define it but also build a backend without vector support (x86-64's
   ffiw64.c) call this from that backend's ffi_prep_cif_machdep.  A type
   nested more deeply than FFI_MAX_AGGREGATE_NESTING is reported as
   containing a vector too, so that it is rejected with FFI_BAD_TYPEDEF
   instead of exhausting the stack here.  */
/* The aggregates type_contains_vector_1 has already entered while
   checking one type.  A struct type may be listed as a member any number
   of times, and a struct nested N levels deep whose members share a type
   is reachable along 2^N paths, so without this the walk would take time
   exponential in the nesting depth.  The inline
   buffer covers ordinary types without allocating.  */
struct vector_scan
{
  ffi_type **seen;
  size_t count, capacity;
  ffi_type *inline_seen[16];
};

/* Returns 1 if TY is or contains a vector, or cannot be checked, and 0
   otherwise.  Each aggregate is entered once, however many paths lead to
   it: one already in SCAN is either being walked or was walked without
   finding a vector (the search stops at the first one), so it is
   skipped.  */
static int
type_contains_vector_1 (ffi_type *ty, unsigned int depth,
			struct vector_scan *scan)
{
  ffi_type **p;
  size_t i;

  if (ty == NULL)
    return 0;
  if (ty->type == FFI_TYPE_VECTOR)
    return 1;
  if (ty->type != FFI_TYPE_STRUCT || ty->elements == NULL)
    return 0;
  if (depth >= FFI_MAX_AGGREGATE_NESTING)
    return 1;

  for (i = 0; i < scan->count; i++)
    if (scan->seen[i] == ty)
      return 0;
  if (scan->count == scan->capacity)
    {
      size_t capacity = 2 * scan->capacity;
      ffi_type **seen;

      if (scan->seen == scan->inline_seen)
	{
	  seen = malloc (capacity * sizeof (ffi_type *));
	  if (seen != NULL)
	    memcpy (seen, scan->inline_seen, sizeof (scan->inline_seen));
	}
      else
	seen = realloc (scan->seen, capacity * sizeof (ffi_type *));
      if (UNLIKELY (seen == NULL))
	/* Refuse a type that cannot be checked.  */
	return 1;
      scan->seen = seen;
      scan->capacity = capacity;
    }
  scan->seen[scan->count++] = ty;

  for (p = ty->elements; *p != NULL; p++)
    {
      /* An emulated array repeats one member; look at it once.  */
      if (p != ty->elements && *p == *(p - 1))
	continue;
      if (type_contains_vector_1 (*p, depth + 1, scan))
	return 1;
    }
  return 0;
}

int FFI_HIDDEN
ffi_type_contains_vector (ffi_type *ty)
{
  struct vector_scan scan;
  int found;

  scan.seen = scan.inline_seen;
  scan.count = 0;
  scan.capacity = sizeof (scan.inline_seen) / sizeof (scan.inline_seen[0]);

  found = type_contains_vector_1 (ty, 0, &scan);

  if (scan.seen != scan.inline_seen)
    free (scan.seen);
  return found;
}

#ifndef __CRIS__
/* The CRIS ABI specifies structure elements to have byte
   alignment only, so it completely overrides this functions,
   which assumes "natural" alignment and padding.  */

/* Perform machine independent ffi_cif preparation, then call
   machine dependent routine. */

/* For non variadic functions isvariadic should be 0 and
   nfixedargs==ntotalargs.

   For variadic calls, isvariadic should be 1 and nfixedargs
   and ntotalargs set as appropriate. nfixedargs must always be >=1 */


ffi_status FFI_HIDDEN ffi_prep_cif_core(ffi_cif *cif, ffi_abi abi,
			     unsigned int isvariadic,
                             unsigned int nfixedargs,
                             unsigned int ntotalargs,
			     ffi_type *rtype, ffi_type **atypes)
{
  unsigned bytes = 0;
  size_t arg_bytes = 0;
  unsigned int i;
  ffi_type **ptr;

  FFI_ASSERT(cif != NULL);
  FFI_ASSERT((!isvariadic) || (nfixedargs >= 1));
  FFI_ASSERT(nfixedargs <= ntotalargs);

  if (! (abi > FFI_FIRST_ABI && abi < FFI_LAST_ABI))
    return FFI_BAD_ABI;

  cif->abi = abi;
  cif->arg_types = atypes;
  cif->nargs = ntotalargs;
  cif->rtype = rtype;

  if (ntotalargs > FFI_MAX_NARGS)
    return FFI_BAD_TYPEDEF;

#ifndef FFI_TARGET_HAS_VECTOR_TYPE
  /* Vector (SIMD) types are only marshalled on ports that opt in.  */
  if (ffi_type_contains_vector (rtype))
    return FFI_BAD_TYPEDEF;
  for (i = 0; i < ntotalargs; i++)
    if (ffi_type_contains_vector (atypes[i]))
      return FFI_BAD_TYPEDEF;
#endif

  cif->flags = 0;
#if (defined(_M_ARM64) || defined(__aarch64__)) && defined(_WIN32)
  cif->is_variadic = isvariadic;
#endif
#if HAVE_LONG_DOUBLE_VARIANT
  ffi_prep_types (abi);
#endif

  /* Initialize the return type if necessary */
  if ((cif->rtype->size == 0)
      && (initialize_aggregate(cif->rtype, NULL) != FFI_OK))
    return FFI_BAD_TYPEDEF;

#ifndef FFI_TARGET_HAS_COMPLEX_TYPE
  if (rtype->type == FFI_TYPE_COMPLEX)
    abort();
#endif
  /* Perform a sanity check on the return type */
  FFI_ASSERT_VALID_TYPE(cif->rtype);
  if (cif->rtype->size > FFI_MAX_ARG_BYTES)
    return FFI_BAD_TYPEDEF;

  /* x86, x86-64 and s390 stack space allocation is handled in prep_machdep. */
#if !defined FFI_TARGET_SPECIFIC_STACK_SPACE_ALLOCATION
  /* Make space for the return structure pointer */
  if ((cif->rtype->type == FFI_TYPE_STRUCT
       || cif->rtype->type == FFI_TYPE_VECTOR)
#ifdef TILE
      && (cif->rtype->size > 10 * FFI_SIZEOF_ARG)
#endif
#ifdef XTENSA
      && (cif->rtype->size > 16)
#endif
     )
    bytes = STACK_ARG_SIZE(sizeof(void*));
#endif

  for (ptr = cif->arg_types, i = cif->nargs; i > 0; i--, ptr++)
    {

      /* Initialize any uninitialized aggregate type definitions */
      if (((*ptr)->size == 0)
	  && (initialize_aggregate((*ptr), NULL) != FFI_OK))
	return FFI_BAD_TYPEDEF;

#ifndef FFI_TARGET_HAS_COMPLEX_TYPE
      if ((*ptr)->type == FFI_TYPE_COMPLEX)
	abort();
#endif
      /* Perform a sanity check on the argument type, do this
	 check after the initialization.  */
      FFI_ASSERT_VALID_TYPE(*ptr);

      /* Bound the whole argument list, whatever the port does with it.  */
      if ((*ptr)->size > FFI_MAX_ARG_BYTES
	  || FFI_ALIGN ((*ptr)->size, 16) > FFI_MAX_ARG_BYTES - arg_bytes)
	return FFI_BAD_TYPEDEF;
      arg_bytes += FFI_ALIGN ((*ptr)->size, 16);

#if !defined FFI_TARGET_SPECIFIC_STACK_SPACE_ALLOCATION
	{
	  /* Add any padding if necessary */
	  if (((*ptr)->alignment - 1) & bytes)
	    bytes = (unsigned)FFI_ALIGN(bytes, (*ptr)->alignment);

#ifdef TILE
	  if (bytes < 10 * FFI_SIZEOF_ARG &&
	      bytes + STACK_ARG_SIZE((*ptr)->size) > 10 * FFI_SIZEOF_ARG)
	    {
	      /* An argument is never split between the 10 parameter
		 registers and the stack.  */
	      bytes = 10 * FFI_SIZEOF_ARG;
	    }
#endif
#ifdef XTENSA
	  if (bytes <= 6*4 && bytes + STACK_ARG_SIZE((*ptr)->size) > 6*4)
	    bytes = 6*4;
#endif

	  /* cif->bytes is an unsigned int: refuse a total it cannot hold
	     rather than let ffi_call allocate the truncated size.  */
	  if (bytes > INT_MAX || (*ptr)->size > INT_MAX - bytes)
	    return FFI_BAD_TYPEDEF;
	  bytes += (unsigned int)STACK_ARG_SIZE((*ptr)->size);
	}
#endif
    }

  cif->bytes = bytes;

  /* Perform machine dependent cif processing */
#ifdef FFI_TARGET_SPECIFIC_VARIADIC
  if (isvariadic)
	return ffi_prep_cif_machdep_var(cif, nfixedargs, ntotalargs);
#endif

  return ffi_prep_cif_machdep(cif);
}
#endif /* not __CRIS__ */

ffi_status ffi_prep_cif(ffi_cif *cif, ffi_abi abi, unsigned int nargs,
			     ffi_type *rtype, ffi_type **atypes)
{
  return ffi_prep_cif_core(cif, abi, 0, nargs, nargs, rtype, atypes);
}

ffi_status ffi_prep_cif_var(ffi_cif *cif,
                            ffi_abi abi,
                            unsigned int nfixedargs,
                            unsigned int ntotalargs,
                            ffi_type *rtype,
                            ffi_type **atypes)
{
  ffi_status rc;
  size_t int_size = ffi_type_sint.size;
  unsigned int i;

  rc = ffi_prep_cif_core(cif, abi, 1, nfixedargs, ntotalargs, rtype, atypes);

  if (rc != FFI_OK)
    return rc;

  for (i = nfixedargs; i < ntotalargs; i++)
    {
      ffi_type *arg_type = atypes[i];
      if (arg_type == &ffi_type_float
          || ((arg_type->type != FFI_TYPE_STRUCT
               && arg_type->type != FFI_TYPE_COMPLEX)
              && arg_type->size < int_size))
        return FFI_BAD_ARGTYPE;
    }

  return FFI_OK;
}

#if FFI_CLOSURES

ffi_status
ffi_prep_closure (ffi_closure* closure,
		  ffi_cif* cif,
		  void (*fun)(ffi_cif*,void*,void**,void*),
		  void *user_data)
{
  return ffi_prep_closure_loc (closure, cif, fun, user_data, closure);
}

#endif

ffi_status
ffi_get_struct_offsets (ffi_abi abi, ffi_type *struct_type, size_t *offsets)
{
  ffi_type tmp;
  ffi_status status;

  if (! (abi > FFI_FIRST_ABI && abi < FFI_LAST_ABI))
    return FFI_BAD_ABI;
  if (struct_type->type != FFI_TYPE_STRUCT)
    return FFI_BAD_TYPEDEF;

#if HAVE_LONG_DOUBLE_VARIANT
  ffi_prep_types (abi);
#endif

  /* Like ffi_prep_cif, never lay out again a type whose size is already
     set: the caller may have chosen its size and alignment (the manual's
     union emulation, which cannot be recomputed from the one element
     listed), and another thread may be reading them in ffi_call.  Compute
     the offsets from a private copy instead.  */
  if (struct_type->size != 0)
    {
      tmp = *struct_type;
      struct_type = &tmp;
    }

  status = initialize_aggregate(struct_type, offsets);
#ifdef FFI_TARGET_SPECIFIC_STRUCT_LAYOUT
  /* Let the port apply the layout corrections its ffi_prep_cif_machdep
     makes (e.g. AIX pads double-first structs to 8 bytes), so that both
     functions report the size and offsets the C compiler uses.  */
  if (status == FFI_OK)
    status = ffi_adjust_struct_layout_machdep (abi, struct_type, offsets);
#endif
  return status;
}

/* Generic ffi_call_plan: a portable fallback compiled on every target that does
   not provide its own accelerated implementation.  The x86-64 SysV backend
   (ffi64.c) defines these with a fast path under __x86_64__ && !__ILP32__, but
   that file is not built for Windows x86-64 (X86_WIN64), which uses ffiw64.c
   instead -- and clang-cl and MSYS/mingw both define __x86_64__ there.  So
   exclude the fallback only when ffi64.c actually provides it; everywhere else
   this plan just records the cif and invoke calls ffi_call, so the API is
   always present and links on all targets.  The cif must outlive the plan. */
#if !(defined(__x86_64__) && !defined(__ILP32__) && !defined(X86_WIN64))

struct ffi_call_plan
{
  ffi_cif *cif;
};

ffi_call_plan *
ffi_call_plan_alloc (ffi_cif *cif)
{
  ffi_call_plan *plan = malloc (sizeof (struct ffi_call_plan));
  if (plan != NULL)
    plan->cif = cif;
  return plan;
}

void
ffi_call_plan_invoke (ffi_call_plan *plan, void (*fn) (void),
		      void *rvalue, void **avalue)
{
  ffi_call (plan->cif, fn, rvalue, avalue);
}

void
ffi_call_plan_free (ffi_call_plan *plan)
{
  free (plan);
}

size_t
ffi_call_plan_size (ffi_call_plan *plan)
{
  /* The generic plan is a bare handle; there is no separate move-list.  */
  return plan != NULL ? sizeof (struct ffi_call_plan) : 0;
}

#endif /* generic ffi_call_plan fallback */
