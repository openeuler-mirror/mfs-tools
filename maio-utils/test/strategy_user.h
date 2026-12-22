#ifndef STRATEGY_USER_H
#define STRATEGY_USER_H

#ifdef __cplusplus
extern "C" {
#endif

int user_init(void);
void user_exit(void);
int user_load(struct maio *io);
int user_evict(struct maio **io);

extern const struct maio_operation user_strategy;

struct maio_operation *register_strategy(void);

#ifdef __cplusplus
}
#endif

#endif
