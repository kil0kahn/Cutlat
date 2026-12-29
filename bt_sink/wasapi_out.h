#ifndef WASAPI_OUT_H
#define WASAPI_OUT_H

#include <stddef.h>
#include <stdint.h>

void wasapi_out_set_device(const char *name_substr);
void wasapi_out_set_buffer_ms(uint32_t ms);
void wasapi_out_set_exclusive(int enable);
void wasapi_out_set_pipe(const char *pipe_name);
void wasapi_out_list_devices(void);
int  wasapi_out_init(uint32_t sample_rate);
void wasapi_out_write_s24le(const uint8_t *data, size_t bytes);
void wasapi_out_write_s16le(const int16_t *data, size_t num_frames);
void wasapi_out_write_f32(const float *data, size_t num_frames, int channels);
void wasapi_out_reset(void);
void wasapi_out_close(void);

#endif
