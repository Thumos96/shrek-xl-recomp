// GCN_LATENCY=<file>: timestamps along the path from a button press to the frame that shows
// it (docs/diagnostics.md, "Input latency"). Off, every call is a test of one flag.
#pragma once
#include <cstdint>

namespace lat {

bool on();
uint64_t now_us();   // steady_clock, microseconds

// A guest frame (the display copy that ends it, numbered as gx::g_frames_submitted counts
// it) reaching each stage of the pipeline.
enum Stage {
    Copy,       // the guest thread issues the display copy
    FeDone,     // the GX front end reaches it
    Queued,     // the transform hands the batch to the renderer's queue
    Taken,      // the render thread takes it
    Rendered,   // render_execute returns (GL calls issued)
    GpuDone,    // the GPU finished the frame's commands (a GL timestamp query)
    Swap0,      // SwapBuffers called
    Swap1,      // SwapBuffers returned
    kStages
};
void frame(uint32_t n, Stage s, uint64_t t = 0);   // t = 0: now
void frame_hash(uint32_t n, uint64_t h);           // a check of the image presented for it
// Frames up to n are complete: write them out.
void flush(uint32_t n);

// A press, at each place it passes: the window event, the frontend setting the pad, and the
// guest's read of the pad (a poll returning a button the previous one did not).
void press_event();
// The frontend setting the pad, every time: how long a press waits for it on average.
void sample_tick();
void press_sample(uint16_t buttons);
void press_poll(uint16_t buttons, uint32_t guest_frame);

}  // namespace lat
