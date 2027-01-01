// Minimal disting NT host for native tests: parameter table, bus memory,
// drawing checks (text must fit the 256×64 screen).
#pragma once

#include <distingnt/api.h>

#include <cstdint>
#include <string>
#include <vector>

extern uint32_t g_cycles_per_call;
extern int16_t  g_params[256];
extern int      g_draws;
extern int      g_textOob;
extern std::vector<std::string> g_texts; // every string drawn since the last clear()
extern int      g_shapeOob;
extern _NT_algorithm* g_alg;
extern int      g_paramDefUpdates;
extern int      g_pageUpdates;
extern void (*g_parameterChanged)(_NT_algorithm*, int);
extern bool     g_logDraw; // print every draw call (renderer)
