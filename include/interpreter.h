/*
 * EmotionPSX — Reference R3000A Interpreter Interface
 */
#ifndef EMOTION_INTERPRETER_H
#define EMOTION_INTERPRETER_H

#include <stdint.h>

int  run_interpreter_chain(uint64_t deadline);
int  run_interpreter_isc(uint64_t deadline);
void interpreter_reset_state(void);

#endif /* EMOTION_INTERPRETER_H */
