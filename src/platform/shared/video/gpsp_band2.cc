// The software renderer again, for the third painting thread of the PS Vita (see GPSP_THREADS in gpsp_renderer.cc)
#ifdef __vita__
#define GPSP_BAND gpsp_paint_band2
#include "gpsp_renderer.cc"
#endif
