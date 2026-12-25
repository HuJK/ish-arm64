// The bit that tells a guest address in a block's jump slots (set: not chained
// yet) from a pointer to the next block's code. For C and for the gadgets.
//
// Android's allocator puts a tag in the top byte of its pointers: 0xb4 by
// default, bits 56 to 59 with memory tagging. Bit 62 is clear in both.
#if defined(__ANDROID__)
#define FAKE_IP_BIT 62
#else
#define FAKE_IP_BIT 63
#endif
#define FAKE_IP (1UL << FAKE_IP_BIT)
