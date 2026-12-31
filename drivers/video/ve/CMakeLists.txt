# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(suniv_ve.c)
zephyr_library_sources(suniv_ve_jpeg.c)
zephyr_library_sources(suniv_ve_jpeg_parse.c)
zephyr_library_sources(suniv_ve_mjpeg.c)
zephyr_library_sources_ifdef(CONFIG_VIDEO_SUNIV_H264
  suniv_ve_h264.c
  suniv_ve_h264_parse.c
  suniv_ve_h264_dpb.c
)

if(CONFIG_VIDEO_SUNIV_M2M)
  zephyr_library_include_directories(${ZEPHYR_BASE}/drivers/video)
  zephyr_library_sources(suniv_ve_video.c)
  zephyr_library_sources_ifdef(CONFIG_VIDEO_SUNIV_M2M_H264
    suniv_ve_au.c
    suniv_ve_video_avc.c
  )
endif()
