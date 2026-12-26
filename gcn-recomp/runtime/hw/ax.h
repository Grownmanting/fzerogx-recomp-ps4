#pragma once
#include <cstdint>

void ax_init();
void ax_process_cmdlist(uint32_t addr, uint16_t size);
// Optional: mix on a worker thread, as the real DSP runs beside the CPU (ax_set_async).
// ax_submit hands a command list to the worker (false when off: mix it now instead);
// ax_join waits for a list in flight. The DSP side joins before anything that could see
// the mix's results: the next mail, an ARAM DMA, an audio DMA block, a reset.
void ax_set_async(bool on);
bool ax_submit(uint32_t addr, uint16_t size);
void ax_join();
