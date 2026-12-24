/*The ending song of Kingdom Hearts: Chain of Memories: a stream decoded by the game's own code*/
#ifndef KHSTREAM_H
#define KHSTREAM_H

#include "Shared.h"

#define KHS_FRAME_MARK		0x53	/*the low byte of a frame's first word*/
#define KHS_FRAME_SAMPLES	512

int KHStreamProc(const ConvContext* ctx);

#endif
