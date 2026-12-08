/* jlog.h: Level 1. A small store of fixed-size slots with all-or-nothing transactions.
 *
 * The store keeps JL_SLOTS slots of JL_SLOT_SIZE bytes in <dir>/table. A transaction changes
 * 1 to JL_MAX_TX slots. After a power cut, the table must look exactly as it did after some
 * transaction T, and T must not be older than the last transaction whose jl_commit() returned 0.
 * A slot that was never written reads as zeros.
 *
 * You may create other files in <dir> (a journal, for example). Everything must survive a power
 * cut: only what reached the eMMC NAND is left, and ext4 replays its own journal on mount.
 */
#ifndef JLOG_H
#define JLOG_H
#include <stddef.h>

#define JL_SLOTS     256
#define JL_SLOT_SIZE 4096
#define JL_MAX_TX    32

typedef struct jlog jlog;

/* Open the store in <dir>, creating it on first use. Recover after a power cut if needed.
 * journal_kb is the journal size the test asks for (tools/params.sh). NULL on error. */
jlog *jl_open(const char *dir, size_t journal_kb);

/* Start a transaction. Only one transaction is open at a time. */
int jl_begin(jlog *j);

/* Stage a new value for a slot in the open transaction (copy JL_SLOT_SIZE bytes from val).
 * A slot appears at most once in a transaction. */
int jl_put(jlog *j, unsigned slot, const void *val);

/* Make the open transaction durable. Return 0 only when every staged slot would survive a power
 * cut that happens right after the return. */
int jl_commit(jlog *j);

/* Read the latest committed value of a slot into val (JL_SLOT_SIZE bytes). */
int jl_get(jlog *j, unsigned slot, void *val);

/* Close the store. Nothing may be lost if the process just exits without calling this. */
int jl_close(jlog *j);

#endif
