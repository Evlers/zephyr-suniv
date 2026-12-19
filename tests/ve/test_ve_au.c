/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Framing and bounds tests for the video decoder access unit parser.
 */

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "suniv_ve_au.h"

int main(void)
{
	struct suniv_ve_au au;
	static const uint8_t annex[] = {0,    0,    0, 1, 7, 1, 0, 0, 1, 8, 2,    0,    0, 1,
					0x65, 0x80, 0, 0, 3, 1, 0, 0, 0, 1, 0x65, 0x40, 0};
	static const uint8_t length[] = {0, 0,    0, 2, 0x67, 1, 0, 0,    0,
					 2, 0x68, 1, 0, 0,    0, 2, 0x41, 0x80};
	uint8_t many[(SUNIV_VE_H264_MAX_MB_ROWS + 1U) * 6];

	assert(!suniv_ve_split_au(annex, sizeof(annex), false, &au));
	assert(au.idr && au.count == 2 && au.slices[0].size == 6 && au.slices[1].size == 2);
	assert(au.sps.size == 2 && au.pps.size == 2);
	assert(!suniv_ve_split_au(length, sizeof(length), true, &au));
	assert(!au.idr && au.count == 1 && au.slices[0].data == length + 16);
	assert(!suniv_ve_split_au(length, 12, true, &au) && !au.count);
	for (size_t i = 13; i < sizeof(length); i++) {
		assert(suniv_ve_split_au(length, i, true, &au) == -EBADMSG);
	}
	assert(suniv_ve_split_au(NULL, 0, false, &au) == -EINVAL);
	assert(suniv_ve_split_au(annex, 4, false, &au) == -EBADMSG);
	assert(suniv_ve_split_au(annex + 4, sizeof(annex) - 4, false, &au) == -EBADMSG);
	for (size_t i = 0; i < sizeof(many) / 6; i++) {
		memcpy(many + i * 6, length + 12, 6);
		if (i) {
			many[i * 6 + 5] = 0x40;
		}
	}
	assert(!suniv_ve_split_au(many, 32 * 6, true, &au) && au.count == 32);
	assert(!suniv_ve_split_au(many, sizeof(many) - 6, true, &au));
	assert(au.count == 68);
	assert(suniv_ve_split_au(many, sizeof(many), true, &au) == -E2BIG);
	many[11] = 0x80;
	assert(suniv_ve_split_au(many, 12, true, &au) == -EBADMSG);
	many[4] = 0x80;
	assert(suniv_ve_split_au(many, 6, true, &au) == -EBADMSG);
	memset(many, 0xff, 4);
	assert(suniv_ve_split_au(many, 6, true, &au) == -EBADMSG);
	puts("VE access unit tests passed");
	return 0;
}
