#pragma once
#include <stdbool.h>

bool wt_reads_quiet(void); // no thread of the game has read a file for 20 ms
bool wt_tex_take(void); // whether a streamed texture's detail came in since the last call
