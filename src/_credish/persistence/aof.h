#ifndef CREDISH_AOF_H
#define CREDISH_AOF_H

struct credish_store;

int aof_open(struct credish_store *store);
int aof_load(struct credish_store *store);
void aof_fsync_bg(struct credish_store *store);  /* call from everysec timer */
void aof_reset(struct credish_store *store);     /* truncate AOF after RDB snapshot in hybrid mode */

#endif /* CREDISH_AOF_H */
