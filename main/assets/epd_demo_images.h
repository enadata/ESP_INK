#ifndef EPD_DEMO_IMAGES_H
#define EPD_DEMO_IMAGES_H

#include <stdint.h>

#include "epd_gdey0426t82.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Clock digits and punctuation are 104 x 48 pixels, packed 8 pixels per byte. */
#define EPD_DEMO_CLOCK_FRAME_WIDTH  104U
#define EPD_DEMO_CLOCK_FRAME_HEIGHT 48U
#define EPD_DEMO_CLOCK_FRAME_SIZE \
    (EPD_DEMO_CLOCK_FRAME_WIDTH * EPD_DEMO_CLOCK_FRAME_HEIGHT / 8U)

/* Full-screen images are 480 x 800 pixels, packed 8 pixels per byte. */
#define EPD_DEMO_FULL_FRAME_SIZE EPD_GDEY0426T82_FRAME_SIZE

extern const uint8_t epd_demo_clock_digits[10][EPD_DEMO_CLOCK_FRAME_SIZE];
extern const uint8_t epd_demo_clock_dot[EPD_DEMO_CLOCK_FRAME_SIZE];
extern const uint8_t epd_demo_clock_blank[EPD_DEMO_CLOCK_FRAME_SIZE];

extern const uint8_t epd_demo_basemap[EPD_DEMO_FULL_FRAME_SIZE];
extern const uint8_t epd_demo_full_image[EPD_DEMO_FULL_FRAME_SIZE];
extern const uint8_t epd_demo_fast_image[EPD_DEMO_FULL_FRAME_SIZE];
extern const uint8_t epd_demo_partial_full_image_1[EPD_DEMO_FULL_FRAME_SIZE];
extern const uint8_t epd_demo_partial_full_image_2[EPD_DEMO_FULL_FRAME_SIZE];
extern const uint8_t epd_demo_partial_full_image_3[EPD_DEMO_FULL_FRAME_SIZE];

#ifdef __cplusplus
}
#endif

#endif /* EPD_DEMO_IMAGES_H */
