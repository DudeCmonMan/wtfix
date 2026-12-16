#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

bool wt_in_frame(void);       // the 3D scene is drawn in play: what is missing may come later
void wt_frame_over(void);     // also when drawing it threw
bool wt_models_reading(void);
bool wt_model_take(void);     // whether a model came in since the last call
int wt_modelstream_stats(char *out, int size);

#ifdef __cplusplus
}
#endif
