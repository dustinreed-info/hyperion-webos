#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "unicapture.h"

int hyperion_client(const char* origin, const char* hostname, int port, bool unix_socket, int priority);
int hyperion_read(void);
void hyperion_shutdown(void);
int hyperion_destroy(void);
void hyperion_cleanup(void);
int hyperion_set_image(const unicapture_state_t* capture, const unsigned char* image, int width, int height);
int hyperion_set_nv12_image(const unicapture_state_t* capture, const uint8_t* y, const uint8_t* uv, int width, int height, int stride_y, int stride_uv);
int hyperion_set_register(const char* origin, int priority);