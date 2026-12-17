#define setup ino_setup
#define loop ino_loop
#include "multi_layer_scroller.ino"
#undef setup
#undef loop
extern "C" void setup() { ino_setup(); }
extern "C" void loop() { ino_loop(); }
void operator delete(void *p, unsigned int) noexcept { free(p); }
void operator delete(void *p) noexcept { free(p); }
