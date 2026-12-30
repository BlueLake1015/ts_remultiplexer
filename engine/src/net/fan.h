/* One producer, many viewers: bounded queues of shared blocks. */
#ifndef TSR_FAN_H
#define TSR_FAN_H
#include "../base/util.h"

typedef struct { volatile int refs; int type; uint32_t ts; bool key, header; int len; uint8_t d[]; } blk;
blk *blk_new(int type, uint32_t ts, const void *d, int n);
void blk_unref(blk *b);

typedef struct fan fan;
typedef struct fan_sub fan_sub;
fan *fan_new(size_t max_bytes);           /* reference counted: the owner and every viewer */
void fan_close(fan *f);                   /* the producer is gone; viewers see the end */
void fan_publish(fan *f, blk *b);         /* takes the block */
void fan_set_headers(fan *f, blk **b, int n); /* sent to each new viewer first; takes the blocks */
int fan_viewers(fan *f);
fan_sub *fan_subscribe(fan *f, bool wait_key);
void fan_unsubscribe(fan_sub *s);
blk *fan_pop(fan_sub *s, int ms);         /* NULL after the time */
bool fan_closed(fan_sub *s);
int64_t fan_dropped(fan_sub *s);
#endif
