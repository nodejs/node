/* -----------------------------------------------------------------------
   tramp.c - Copyright (c) 2020 Madhavan T. Venkataraman
             Copyright (c) 2022, 2026 Anthony Green

   API and support functions for managing statically defined closure
   trampolines.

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

#include <fficonfig.h>

#ifdef FFI_EXEC_STATIC_TRAMP

/* -------------------------- Headers and Definitions ---------------------*/
/*
 * Add support for other OSes later. For now, it is just Linux and Cygwin.
 */

#if defined (__linux__) || defined (__CYGWIN__)
#ifdef __linux__
#define _GNU_SOURCE 1
#endif

#include <ffi.h>
#include <ffi_common.h>

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <tramp.h>
#ifdef __linux__
#include <linux/limits.h>
#include <linux/types.h>
#include <link.h>
#endif
#ifdef __CYGWIN__
#include <limits.h>
#endif
#endif

/*
 * Each architecture defines static code for a trampoline code table. The
 * trampoline code table is mapped into the address space of a process.
 *
 * The following architecture specific function returns:
 *
 *	- the address of the trampoline code table in the text segment
 *	- the size of each trampoline in the trampoline code table
 *	- the size of the mapping for the whole trampoline code table
 */
void __attribute__((weak)) *ffi_tramp_arch (size_t *tramp_size,
  size_t *map_size);

/* ------------------------- Trampoline Data Structures --------------------*/

struct tramp;

/*
 * Trampoline table. Manages one trampoline code table and one trampoline
 * parameter table.
 *
 * prev, next	Links in the global trampoline table list.
 * code_table	Trampoline code table mapping.
 * parm_table	Trampoline parameter table mapping.
 * array	Array of trampolines malloced.
 * free		List of free trampolines.
 * nfree	Number of free trampolines.
 */
struct tramp_table
{
  struct tramp_table *prev;
  struct tramp_table *next;
  void *code_table;
  void *parm_table;
  struct tramp *array;
  struct tramp *free;
  int nfree;
};

/*
 * Parameters for each trampoline.
 *
 * data
 *	Data for the target code that the trampoline jumps to.
 * target
 *	Target code that the trampoline jumps to.
 */
struct tramp_parm
{
  void *data;
  void *target;
};

/*
 * Trampoline structure for each trampoline.
 *
 * prev, next	Links in the trampoline free list of a trampoline table.
 * table	Trampoline table to which this trampoline belongs.
 * code		Address of this trampoline in the code table mapping.
 * parm		Address of this trampoline's parameters in the parameter
 *		table mapping.
 */
struct tramp
{
  struct tramp *prev;
  struct tramp *next;
  struct tramp_table *table;
  void *code;
  struct tramp_parm *parm;
};

enum tramp_globals_status {
	TRAMP_GLOBALS_UNINITIALIZED = 0,
	TRAMP_GLOBALS_PASSED,
	TRAMP_GLOBALS_FAILED,
};

/*
 * Trampoline globals.
 *
 * fd
 *	File descriptor of binary file that contains the trampoline code table.
 * dev, ino
 *	Identity of the file fd referred to when it was opened. The host can
 *	close fd behind libffi's back, and the number then gets reused.
 * offset
 *	Offset of the trampoline code table in that file.
 * text
 *	Address of the trampoline code table in the text segment.
 * map_size
 *	Size of the trampoline code table mapping.
 * size
 *	Size of one trampoline in the trampoline code table.
 * ntramp
 *	Total number of trampolines in the trampoline code table.
 * free_tables
 *	List of trampoline tables that contain free trampolines.
 * nfree_tables
 *	Number of trampoline tables that contain free trampolines.
 * status
 *	Initialization status.
 */
struct tramp_globals
{
  int fd;
  dev_t dev;
  ino_t ino;
  off_t offset;
  void *text;
  size_t map_size;
  size_t size;
  int ntramp;
  struct tramp_table *free_tables;
  int nfree_tables;
  enum tramp_globals_status status;
};

static struct tramp_globals tramp_globals;

/* --------------------- Trampoline File Initialization --------------------*/

/*
 * The trampoline file is the file used to map the trampoline code table into
 * the address space of a process. There are two ways to get this file:
 *
 * - From the OS. E.g., on Linux, /proc/self/maps lists all the memory
 *   mappings of the process. For file-backed mappings, maps supplies the
 *   file name and the file offset. Using this, we can locate the mapping
 *   that maps libffi and get the path to the libffi binary. And, we can
 *   compute the offset of the trampoline code table within that binary.
 *   Each code table mapped from the file is compared with the code table in
 *   the text segment before it is used.
 *
 * - Else, if we can create a temporary file, we can write the trampoline code
 *   table from the text segment into the temporary file.
 *
 * The first method is the preferred one. If the OS security subsystem
 * disallows mapping unsigned files with PROT_EXEC, then the second method
 * will fail.
 *
 * If an OS allows the trampoline code table in the text segment to be
 * directly remapped (e.g., MACH vm_remap ()), then we don't need the
 * trampoline file.
 */
static int tramp_table_alloc (void);

#if defined (__linux__) || defined (__CYGWIN__)

/*
 * Setting up static trampolines can fail because they cannot be used in this
 * process at all (e.g., no /proc and no temporary file that can be mapped
 * PROT_EXEC), or because the process was out of file descriptors or memory
 * at that moment.  Only the former may be remembered as "not supported":
 * caching the latter would put every closure of the process in writable and
 * executable memory after a shortage that lasted for one call.
 *
 * The functions below return 1 on success, 0 if static trampolines cannot be
 * used, and -1 if they could not be set up this time.  This function
 * classifies the failure of the call that just set errno.
 */
static int
tramp_failure (void)
{
  switch (errno)
    {
    case EMFILE:
    case ENFILE:
    case ENOMEM:
    case EAGAIN:
      return -1;
    default:
      return 0;
    }
}

/*
 * Record which file tramp_globals.fd refers to.
 */
static int
ffi_tramp_fd_remember (void)
{
  struct stat st;

  if (fstat (tramp_globals.fd, &st) != 0)
    return 0;
  tramp_globals.dev = st.st_dev;
  tramp_globals.ino = st.st_ino;
  return 1;
}

/*
 * Check that tramp_globals.fd still refers to the file it was opened for.
 * libffi keeps it open for the life of the process, but the host does not
 * know about it: a host that closes descriptors it did not open (e.g.,
 * closefrom (3) when it becomes a daemon) closes it, and the number then
 * goes to the next file the host opens.  Mapping that file as code would
 * run its contents.
 */
static int
ffi_tramp_fd_is_ours (void)
{
  struct stat st;

  return (tramp_globals.fd != -1
	  && fstat (tramp_globals.fd, &st) == 0
	  && st.st_dev == tramp_globals.dev
	  && st.st_ino == tramp_globals.ino);
}

#ifdef __linux__
/*
 * The name of the loaded object that contains ADDR, as the dynamic loader
 * recorded it.  It can differ from the kernel's name for the file in
 * /proc/self/maps, which a process in another mount namespace (an
 * application sandbox, for instance) may be unable to open.  The main
 * program has no name in the link map; /proc/self/exe stands for it.
 *
 * Only absolute names are accepted.  A relative name was resolved against
 * the working directory at load time and may name a different file now.
 */
struct ffi_tramp_object
{
  uintptr_t addr;
  char *name;
  size_t name_size;
  int found;
};

static int
ffi_tramp_find_object (struct dl_phdr_info *info, size_t size MAYBE_UNUSED,
		       void *data)
{
  struct ffi_tramp_object *obj = data;
  size_t i;

  for (i = 0; i < (size_t) info->dlpi_phnum; i++)
    {
      const ElfW(Phdr) *phdr = &info->dlpi_phdr[i];
      uintptr_t start;

      if (phdr->p_type != PT_LOAD)
	continue;

      start = (uintptr_t) info->dlpi_addr + phdr->p_vaddr;
      if (obj->addr >= start && obj->addr < start + phdr->p_memsz)
	{
	  const char *name = info->dlpi_name;

	  if (name == NULL || *name == '\0')
	    name = "/proc/self/exe";

	  if (*name == '/'
	      && strlen (name) < obj->name_size)
	    {
	      strcpy (obj->name, name);
	      obj->found = 1;
	    }
	  return 1;
	}
    }

  return 0;
}

static int
ffi_tramp_loader_path (uintptr_t addr, char *buf, size_t size)
{
  struct ffi_tramp_object obj;

  obj.addr = addr;
  obj.name = buf;
  obj.name_size = size;
  obj.found = 0;

  dl_iterate_phdr (ffi_tramp_find_object, &obj);
  return obj.found;
}
#endif /* __linux__ */

static int
ffi_tramp_get_libffi (void)
{
  FILE *fp;
  char perm[10], dev[10];
  unsigned long start, end, offset, inode;
  uintptr_t addr = (uintptr_t) tramp_globals.text;
  int nfields, found, path_off, ret, fd;
  char *line = NULL, *path = NULL, *nl;
  size_t line_size = 0;
  struct stat st;
  int open_flags = O_RDONLY;

#ifdef O_CLOEXEC
  open_flags |= O_CLOEXEC;
#endif

  /*
   * Use /proc/self rather than /proc/<getpid ()>.  getpid () is relative to
   * the caller's PID namespace, while the numbered entries of a procfs
   * mount belong to the namespace it was mounted for, so in a PID namespace
   * that still sees an outer /proc, /proc/<getpid ()>/maps would describe
   * some other process.
   */
  /*
   * Open it close-on-exec, so that a program another thread execs while we
   * read does not inherit a descriptor to our address-space layout.
   */
  fd = open ("/proc/self/maps", open_flags);
  if (fd == -1)
    return tramp_failure ();
  fp = fdopen (fd, "r");
  if (fp == NULL)
    {
      ret = tramp_failure ();
      close (fd);
      return ret;
    }

  found = 0;
  inode = 0;
  /*
   * Read whole lines.  The kernel prints a mapping's path however long it
   * is, so with a fixed-size buffer a long line would come back in pieces,
   * and the later pieces, whose text comes from directory names anybody
   * may choose, would be parsed as entries of their own.
   * The kernel escapes newlines in names, so every
   * line read here starts with fields written by the kernel.
   */
  while (getline (&line, &line_size, fp) != -1) {
    /*
     * Parse the six fixed fields and record where the path begins with %n.
     * The path is taken as the rest of the line rather than with a "%s"
     * field because the kernel does not escape spaces in the maps name
     * field, so "%s" would truncate a path that contains a space and libffi
     * could open and map the wrong file (GHSA-fq46-69xf-x5gf).
     */
    path_off = 0;
    nfields = sscanf (line, "%lx-%lx %9s %lx %9s %lu %n",
      &start, &end, perm, &offset, dev, &inode, &path_off);
    if (nfields != 6 || path_off == 0)
      continue;

    if (addr >= start && addr < end) {
      tramp_globals.offset = offset + (addr - start);
      path = line + path_off;
      found = 1;
      break;
    }
  }
  fclose (fp);

  /*
   * If no mapping contains the code table there is nothing to map.  An
   * empty or unusable path is not final: the loader's name for the object
   * is tried below, and the temp-file trampoline is the last resort.
   */
  if (!found)
    {
      free (line);
      return 0;
    }

  /* Drop the trailing newline so the path can be opened.  */
  nl = strchr (path, '\n');
  if (nl != NULL)
    *nl = '\0';

  tramp_globals.fd = -1;
  if (*path != '\0')
    {
      tramp_globals.fd = open (path, open_flags);
      if (tramp_globals.fd == -1 && tramp_failure () < 0)
	{
	  /* Out of descriptors or memory: decide nothing now.  */
	  free (line);
	  return -1;
	}
    }
  free (line);

  /*
   * Verify that the file just opened is the file that backs the mapping we
   * selected, by comparing its inode with the one from the maps line.
   * Without this the path could have been replaced, or be a symlink to
   * another file, between reading the maps line and the open, letting an
   * attacker substitute the bytes libffi maps as executable trampoline code
   * (GHSA-fq46-69xf-x5gf).  Only the inode is compared: the device number in
   * /proc/self/maps does not match stat(2)'s st_dev on btrfs, overlayfs and
   * some other filesystems, so comparing st_dev would reject the real file
   * there.  A file that fails this check is not used.
   */
  if (tramp_globals.fd != -1
      && (fstat (tramp_globals.fd, &st) != 0
	  || (unsigned long) st.st_ino != inode))
    {
      close (tramp_globals.fd);
      tramp_globals.fd = -1;
    }

#ifdef __linux__
  if (tramp_globals.fd == -1)
    {
      char loader_path[PATH_MAX];

      /*
       * The maps name is the kernel's name for the file and may not be
       * usable from this process's mount namespace.  Try the name the
       * dynamic loader used.  Its inode cannot be compared with the maps
       * entry (the same file seen through another mount can have another
       * inode number), so this descriptor is trusted only because
       * tramp_table_map () compares every code table mapped from it with
       * the code table in our own text before any trampoline is handed
       * out.
       */
      if (ffi_tramp_loader_path (addr, loader_path, sizeof (loader_path)))
	{
	  tramp_globals.fd = open (loader_path, open_flags);
	  if (tramp_globals.fd == -1 && tramp_failure () < 0)
	    return -1;
	}
    }
#endif

  if (tramp_globals.fd == -1)
    return 0;

  if (fstat (tramp_globals.fd, &st) != 0)
    {
      close (tramp_globals.fd);
      tramp_globals.fd = -1;
      return 0;
    }
  tramp_globals.dev = st.st_dev;
  tramp_globals.ino = st.st_ino;

  /*
   * Allocate a trampoline table just to make sure that the trampoline code
   * table can be mapped.
   */
  ret = tramp_table_alloc ();
  if (ret <= 0)
    {
      close (tramp_globals.fd);
      tramp_globals.fd = -1;
    }
  return ret;
}

#endif /* defined (__linux__) || defined (__CYGWIN__) */

#if defined (__linux__) || defined (__CYGWIN__)

/*
 * Every trampoline code table is a private mapping of tramp_globals.fd, so a
 * write to the file shows up in all of them. The temporary file is opened
 * read-write and the descriptor survives fork (), so once the code table has
 * been written, make the file immutable: seal it (memfd) or else make it
 * read-only for everyone but its owner and replace the descriptor with a
 * read-only one.
 */
static int
ffi_tramp_seal_temp_file (void)
{
  char path[64];
  int fd;
  int open_flags = O_RDONLY;

#ifdef F_ADD_SEALS
  if (fcntl (tramp_globals.fd, F_ADD_SEALS,
	     F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) == 0)
    return 1;
#endif

#ifdef O_CLOEXEC
  open_flags |= O_CLOEXEC;
#endif

  /* A read-only descriptor alone is not enough: a child under another uid
     could reopen /proc/self/fd/N for writing, and a memfd is mode 0777.
     Take away write permission first.  */
  if (fchmod (tramp_globals.fd, S_IRUSR) != 0)
    return 0;

  snprintf (path, sizeof (path), "/proc/self/fd/%d", tramp_globals.fd);
  fd = open (path, open_flags);
  if (fd == -1)
    return 0;

  close (tramp_globals.fd);
  tramp_globals.fd = fd;
  return 1;
}

static int
ffi_tramp_get_temp_file (void)
{
  ssize_t count;
  int ret;

  tramp_globals.offset = 0;

  /* open_temp_exec_file () leaves errno alone if it has nothing to try.  */
  errno = 0;
  tramp_globals.fd = open_temp_exec_file ();
  if (tramp_globals.fd == -1)
    return tramp_failure ();

  /*
   * Write the trampoline code table into the temporary file, make the file
   * read-only and allocate a trampoline table to make sure that the temporary
   * file can be mapped.
   */
  count = write(tramp_globals.fd, tramp_globals.text, tramp_globals.map_size);
  if (count < 0)
    ret = tramp_failure ();
  else if ((size_t)count != tramp_globals.map_size
	   || !ffi_tramp_seal_temp_file () || !ffi_tramp_fd_remember ())
    ret = 0;
  else
    ret = tramp_table_alloc ();
  if (ret > 0)
    return 1;

  close (tramp_globals.fd);
  tramp_globals.fd = -1;
  return ret;
}

#endif /* defined (__linux__) || defined (__CYGWIN__) */

/* ------------------------ OS-specific Initialization ----------------------*/

#if defined (__linux__) || defined (__CYGWIN__)

static int
ffi_tramp_init_os (void)
{
  int ret;

  /*
   * Fall back to the temporary file only if the first method cannot work,
   * not if it merely ran out of resources.
   */
  ret = ffi_tramp_get_libffi ();
  if (ret != 0)
    return ret;
  return ffi_tramp_get_temp_file ();
}

#endif /* defined (__linux__) || defined (__CYGWIN__) */

/* --------------------------- OS-specific Locking -------------------------*/

#if defined (__linux__) || defined (__CYGWIN__)

static pthread_mutex_t tramp_globals_mutex = PTHREAD_MUTEX_INITIALIZER;

static void
ffi_tramp_lock(void)
{
  pthread_mutex_lock (&tramp_globals_mutex);
}

static void
ffi_tramp_unlock(void)
{
  pthread_mutex_unlock (&tramp_globals_mutex);
}

#endif /* defined (__linux__) || defined (__CYGWIN__) */

/* ------------------------ OS-specific Memory Mapping ----------------------*/

/*
 * Create a trampoline code table mapping and a trampoline parameter table
 * mapping. The two mappings must be adjacent to each other for PC-relative
 * access.
 *
 * For each trampoline in the code table, there is a corresponding parameter
 * block in the parameter table. The size of the parameter block is the same
 * as the size of the trampoline. This means that the parameter block is at
 * a fixed offset from its trampoline making it easy for a trampoline to find
 * its parameters using PC-relative access.
 *
 * The parameter block will contain a struct tramp_parm. This means that
 * sizeof (struct tramp_parm) cannot exceed the size of a parameter block.
 */

#if defined (__linux__) || defined (__CYGWIN__)

static int
tramp_table_map (struct tramp_table *table)
{
  char *addr;
  int ret;

  /*
   * Create an anonymous mapping twice the map size. The top half will be used
   * for the code table. The bottom half will be used for the parameter table.
   */
  addr = mmap (NULL, tramp_globals.map_size * 2, PROT_READ | PROT_WRITE,
    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (addr == MAP_FAILED)
    return tramp_failure ();

  /*
   * Replace the top half of the anonymous mapping with the code table mapping.
   */
  table->code_table = mmap (addr, tramp_globals.map_size, PROT_READ | PROT_EXEC,
    MAP_PRIVATE | MAP_FIXED, tramp_globals.fd, tramp_globals.offset);
  if (table->code_table == MAP_FAILED)
    {
      ret = tramp_failure ();
      (void) munmap (addr, tramp_globals.map_size * 2);
      return ret;
    }

  /*
   * Every trampoline handed out from this table will run the bytes just
   * mapped, so make sure they are the trampoline code table and not
   * whatever another file holds at that offset.  The file was found by
   * name and is kept open by descriptor number, and either can end up
   * referring to a file libffi did not mean to use.
   */
  if (memcmp (table->code_table, tramp_globals.text,
	      tramp_globals.map_size) != 0)
    {
      (void) munmap (addr, tramp_globals.map_size * 2);
      return 0;
    }

  table->parm_table = table->code_table + tramp_globals.map_size;
  return 1;
}

static void
tramp_table_unmap (struct tramp_table *table)
{
  (void) munmap (table->code_table, tramp_globals.map_size);
  (void) munmap (table->parm_table, tramp_globals.map_size);
}

#endif /* defined (__linux__) || defined (__CYGWIN__) */

/* ------------------------ Trampoline Initialization ----------------------*/

/*
 * Initialize the static trampoline feature.
 *
 * Return 1 if static trampolines are in use and 0 if they cannot be used in
 * this process; either answer is final.  Return -1 if they could not be set
 * up for want of file descriptors or memory; nothing is decided then, and
 * the next call tries again.
 */
static int
ffi_tramp_init (void)
{
  long page_size;
  int ret;

  if (tramp_globals.status == TRAMP_GLOBALS_PASSED)
    return 1;

  if (tramp_globals.status == TRAMP_GLOBALS_FAILED)
    return 0;

  if (ffi_tramp_arch == NULL)
    {
      tramp_globals.status = TRAMP_GLOBALS_FAILED;
      return 0;
    }

  tramp_globals.free_tables = NULL;
  tramp_globals.nfree_tables = 0;

  /*
   * Get trampoline code table information from the architecture.
   */
  tramp_globals.text = ffi_tramp_arch (&tramp_globals.size,
    &tramp_globals.map_size);
  tramp_globals.ntramp = tramp_globals.map_size / tramp_globals.size;

  /*
   * The trampoline code table is a single, fixed-size mapping.  If the
   * system page size is larger than that mapping, the static trampoline
   * mechanism cannot be used.  Both values are invariant for the life of
   * the process, so cache the FAILED verdict rather than re-running the
   * whole initialization on every allocation.
   */
  page_size = sysconf (_SC_PAGESIZE);
  if (page_size >= 0 && (size_t)page_size > tramp_globals.map_size)
    {
      tramp_globals.status = TRAMP_GLOBALS_FAILED;
      return 0;
    }

  ret = ffi_tramp_init_os ();
  if (ret > 0)
    tramp_globals.status = TRAMP_GLOBALS_PASSED;
  else if (ret == 0)
    tramp_globals.status = TRAMP_GLOBALS_FAILED;
  return ret;
}

/* ---------------------- Trampoline Table functions ---------------------- */

/* This code assumes that malloc () is available on all OSes. */

static void tramp_add (struct tramp *tramp);

/*
 * Allocate and initialize a trampoline table.  Return 1 on success.  On
 * failure, return -1 if we ran out of memory or mappings, and 0 if the code
 * table cannot be mapped at all.
 */
static int
tramp_table_alloc (void)
{
  struct tramp_table *table;
  struct tramp *tramp_array, *tramp;
  size_t size;
  char *code, *parm;
  int i, ret;

  /*
   * If we already have tables with free trampolines, there is no need to
   * allocate a new table.
   */
  if (tramp_globals.nfree_tables > 0)
    return 1;

  /*
   * Allocate a new trampoline table structure.
   */
  table = malloc (sizeof (*table));
  if (table == NULL)
    return -1;

  /*
   * Allocate new trampoline structures.
   */
  ret = -1;
  tramp_array = malloc (sizeof (*tramp) * tramp_globals.ntramp);
  if (tramp_array == NULL)
    goto free_table;

  /*
   * Map a code table and a parameter table into the caller's address space.
   */
  ret = tramp_table_map (table);
  if (ret <= 0)
    {
      /*
       * Failed to map the code and parameter tables.
       */
      goto free_tramp_array;
    }

  /*
   * Initialize the trampoline table.
   */
  table->array = tramp_array;
  table->free = NULL;
  table->nfree = 0;

  /*
   * Populate the trampoline table free list. This will also add the trampoline
   * table to the global list of trampoline tables.
   */
  size = tramp_globals.size;
  code = table->code_table;
  parm = table->parm_table;
  for (i = 0; i < tramp_globals.ntramp; i++)
    {
      tramp = &tramp_array[i];
      tramp->table = table;
      tramp->code = code;
      tramp->parm = (struct tramp_parm *) parm;
      tramp_add (tramp);

      code += size;
      parm += size;
    }
  /* Success */
  return 1;

/* Failure */
free_tramp_array:
  free (tramp_array);
free_table:
  free (table);
  return ret;
}

/*
 * Free a trampoline table.
 */
static void
tramp_table_free (struct tramp_table *table)
{
  tramp_table_unmap (table);
  free (table->array);
  free (table);
}

/*
 * Add a new trampoline table to the global table list.
 */
static void
tramp_table_add (struct tramp_table *table)
{
  table->next = tramp_globals.free_tables;
  table->prev = NULL;
  if (tramp_globals.free_tables != NULL)
    tramp_globals.free_tables->prev = table;
  tramp_globals.free_tables = table;
  tramp_globals.nfree_tables++;
}

/*
 * Delete a trampoline table from the global table list.
 */
static void
tramp_table_del (struct tramp_table *table)
{
  tramp_globals.nfree_tables--;
  if (table->prev != NULL)
    table->prev->next = table->next;
  if (table->next != NULL)
    table->next->prev = table->prev;
  if (tramp_globals.free_tables == table)
    tramp_globals.free_tables = table->next;
}

/* ------------------------- Trampoline functions ------------------------- */

/*
 * Add a trampoline to its trampoline table.
 */
static void
tramp_add (struct tramp *tramp)
{
  struct tramp_table *table = tramp->table;

  tramp->next = table->free;
  tramp->prev = NULL;
  if (table->free != NULL)
    table->free->prev = tramp;
  table->free = tramp;
  table->nfree++;

  if (table->nfree == 1)
    tramp_table_add (table);

  /*
   * We don't want to keep too many free trampoline tables lying around.
   */
  if (table->nfree == tramp_globals.ntramp &&
    tramp_globals.nfree_tables > 1)
    {
      tramp_table_del (table);
      tramp_table_free (table);
    }
}

/*
 * Remove a trampoline from its trampoline table.
 */
static void
tramp_del (struct tramp *tramp)
{
  struct tramp_table *table = tramp->table;

  table->nfree--;
  if (tramp->prev != NULL)
    tramp->prev->next = tramp->next;
  if (tramp->next != NULL)
    tramp->next->prev = tramp->prev;
  if (table->free == tramp)
    table->free = tramp->next;

  if (table->nfree == 0)
    tramp_table_del (table);
}

/* ------------------------ Trampoline API functions ------------------------ */

/*
 * Return 1 if closures use static trampolines, 0 if they do not, and -1 if
 * that could not be decided yet (see ffi_tramp_init ()).  A caller that gets
 * -1 must fail instead of allocating closure memory.  No closure exists
 * before 0 or 1 has been returned, so callers that are handed a closure
 * never see -1.
 */
int
ffi_tramp_is_supported(void)
{
  int ret;

  ffi_tramp_lock();
  ret = ffi_tramp_init ();
  ffi_tramp_unlock();
  return ret;
}

/*
 * Allocate a trampoline and return its opaque address.
 */
void *
ffi_tramp_alloc (int flags)
{
  struct tramp *tramp;

  ffi_tramp_lock();

  if (ffi_tramp_init () <= 0 || flags != 0)
    {
      ffi_tramp_unlock();
      return NULL;
    }

  /*
   * A new code table is about to be mapped from tramp_globals.fd.  If the
   * descriptor no longer refers to our file, leave the number to whoever
   * owns it now and acquire the trampoline file again; that also maps the
   * new table.
   */
  if (tramp_globals.nfree_tables == 0 && !ffi_tramp_fd_is_ours ())
    {
      tramp_globals.fd = -1;
      if (ffi_tramp_init_os () <= 0)
	{
	  ffi_tramp_unlock();
	  return NULL;
	}
    }

  if (tramp_table_alloc () <= 0)
    {
      ffi_tramp_unlock();
      return NULL;
    }

  tramp = tramp_globals.free_tables->free;
  tramp_del (tramp);

  ffi_tramp_unlock();

  return tramp;
}

/*
 * Set the parameters for a trampoline.
 */
void
ffi_tramp_set_parms (void *arg, void *target, void *data)
{
  struct tramp *tramp = arg;

  ffi_tramp_lock();
  tramp->parm->target = target;
  tramp->parm->data = data;
  ffi_tramp_unlock();
}

/*
 * Get the invocation address of a trampoline.
 */
void *
ffi_tramp_get_addr (void *arg)
{
  struct tramp *tramp = arg;
  void *addr;

  ffi_tramp_lock();
  addr = tramp->code;
  ffi_tramp_unlock();

  return addr;
}

/*
 * Free a trampoline.
 */
void
ffi_tramp_free (void *arg)
{
  struct tramp *tramp = arg;

  ffi_tramp_lock();
  tramp_add (tramp);
  ffi_tramp_unlock();
}

/* ------------------------------------------------------------------------- */

#else /* !FFI_EXEC_STATIC_TRAMP */

#include <stddef.h>

int
ffi_tramp_is_supported(void)
{
  return 0;
}

void *
ffi_tramp_alloc (int flags)
{
  return NULL;
}

void
ffi_tramp_set_parms (void *arg, void *target, void *data)
{
}

void *
ffi_tramp_get_addr (void *arg)
{
  return NULL;
}

void
ffi_tramp_free (void *arg)
{
}

#endif /* FFI_EXEC_STATIC_TRAMP */
