#ifndef __CHMARCHIVE_H_
#define __CHMARCHIVE_H_

#include <cstdint>

/*
  Minimal CHM archive access layer built on top of libmspack.

  The interface deliberately mirrors the handful of CHMLIB calls xCHM uses, so the rest of the code base does not
  need to know which library does the actual parsing and decompression.
 */

struct mschmd_file;

//! An open CHM archive.
struct chmFile;

//! An object (file) inside an archive. Only valid until the archive it was resolved from is closed; using it with
//! any other archive fails.
struct chmUnitInfo {
    uint64_t           length {0};
    uint64_t           archive {0};
    const mschmd_file* file {nullptr};
};

constexpr int CHM_RESOLVE_SUCCESS {0};
constexpr int CHM_RESOLVE_FAILURE {1};

//! Opens an archive. Returns nullptr if the file can't be read or isn't a (sane) CHM.
chmFile* chm_open(const char* filename);

//! Closes an archive and invalidates every chmUnitInfo resolved from it.
void chm_close(chmFile* h);

//! Looks up an object by its absolute path (e.g. "/#SYSTEM"). The lookup is case-insensitive, like CHMLIB's. Objects
//! bigger than 1 GiB are not found.
int chm_resolve_object(chmFile* h, const char* objPath, chmUnitInfo* ui);

//! Copies up to len bytes starting at offset addr of the object into buf. Returns the number of bytes copied, 0 on
//! failure. The request is clamped to the end of the object.
int64_t chm_retrieve_object(chmFile* h, chmUnitInfo* ui, unsigned char* buf, uint64_t addr, int64_t len);

#endif
