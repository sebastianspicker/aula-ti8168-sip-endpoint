/* The camera's AAC and the echo canceller with the real FAAD2 and SpeexDSP. */
#include "aula_sipd/media_aac.h"
#include "aula_sipd/media_aec.h"
#include "aula_test.h"

#include <stdint.h>
#include <string.h>

/* AAC-LC, 48 kHz, stereo, and one frame of silence in that format. */
static const uint8_t stream_config[] = {0x11U, 0x90U};
static const uint8_t silence[] = {0x21U, 0x00U, 0x49U, 0x90U, 0x02U,
                                  0x19U, 0x00U, 0x23U, 0x80U};

static uint32_t random_state = UINT32_C(0x1234567);

static uint32_t next_random(void) {
  random_state ^= random_state << 13;
  random_state ^= random_state >> 17;
  random_state ^= random_state << 5;
  return random_state;
}

static void test_aac_becomes_telephone_audio(void) {
  aula_aac_config config;
  aula_aac_decoder *decoder = NULL;
  uint8_t pcm[4096];
  size_t bytes = 0U;
  size_t loud = 0U;
  unsigned int frame;
  AULA_CHECK(aula_aac_native_pipeline_available() == 1);
  AULA_CHECK_STATUS(aula_aac_parse_audio_specific_config(
      (aula_bytes){stream_config, sizeof(stream_config)}, &config), AULA_STATUS_OK);
  AULA_CHECK(config.sample_rate == 48000U && config.channels == 2U);
  AULA_CHECK_STATUS(aula_aac_decoder_create(&config, &decoder), AULA_STATUS_OK);
  for (frame = 0U; frame < 100U; ++frame) {
    aula_mutable_bytes output = {pcm, sizeof(pcm), 0U};
    aula_status status = aula_aac_decoder_decode(
        decoder, (aula_bytes){silence, sizeof(silence)}, &output);
    size_t index;
    /* The decoder may hold back its first frame. */
    AULA_CHECK(status == AULA_STATUS_OK || (frame == 0U && status == AULA_STATUS_AGAIN));
    for (index = 0U; index < output.length; ++index)
      loud += pcm[index] != 0U && pcm[index] != 0xffU ? 1U : 0U;
    bytes += output.length;
  }
  /* 1024 samples at 48 kHz are 170.7 samples of 16 bits at 8 kHz. */
  AULA_CHECK(bytes > 98U * 341U && bytes < 100U * 342U);
  AULA_CHECK(loud == 0U);
  aula_aac_decoder_destroy(decoder);
}

static void test_damaged_aac_does_not_end_the_decoder(void) {
  aula_aac_config config = {48000U, 2U, 2U};
  aula_aac_decoder *decoder = NULL;
  uint8_t pcm[4096];
  unsigned int round;
  AULA_CHECK_STATUS(aula_aac_decoder_create(&config, &decoder), AULA_STATUS_OK);
  for (round = 0U; round < 2000U; ++round) {
    uint8_t frame[64];
    size_t length = 1U + next_random() % sizeof(frame);
    size_t index;
    aula_mutable_bytes output = {pcm, sizeof(pcm), 0U};
    for (index = 0U; index < length; ++index)
      frame[index] = index < sizeof(silence) && (next_random() & 3U) != 0U ?
          silence[index] : (uint8_t)next_random();
    (void)aula_aac_decoder_decode(decoder, (aula_bytes){frame, length}, &output);
    AULA_CHECK(output.length <= output.capacity);
  }
  aula_aac_decoder_destroy(decoder);
}

static uint64_t energy(const int16_t *samples) {
  uint64_t sum = 0U;
  size_t index;
  for (index = 0U; index < AULA_AEC_FRAME_SAMPLES; ++index)
    sum += (uint64_t)((int64_t)samples[index] * samples[index]);
  return sum;
}

static void test_echo_is_reduced(void) {
  aula_aec_config config = {1, 0U, 1};
  aula_aec_status status;
  aula_aec *aec = NULL;
  uint64_t before = 0U;
  uint64_t after = 0U;
  unsigned int frame;
  AULA_CHECK(aula_aec_native_available() == 1);
  AULA_CHECK_STATUS(aula_aec_create(&config, &aec), AULA_STATUS_OK);
  /* The microphone hears only what the loudspeaker plays, at half the level. */
  for (frame = 0U; frame < 300U; ++frame) {
    int16_t far_end[AULA_AEC_FRAME_SAMPLES];
    int16_t near_end[AULA_AEC_FRAME_SAMPLES];
    int16_t cleaned[AULA_AEC_FRAME_SAMPLES];
    aula_mutable_bytes output = {(uint8_t *)cleaned, sizeof(cleaned), 0U};
    size_t index;
    for (index = 0U; index < AULA_AEC_FRAME_SAMPLES; ++index) {
      far_end[index] = (int16_t)((int32_t)(next_random() % 16000U) - 8000);
      near_end[index] = (int16_t)(far_end[index] / 2);
    }
    AULA_CHECK_STATUS(aula_aec_push_reference(
        aec, (aula_bytes){(const uint8_t *)far_end, sizeof(far_end)}), AULA_STATUS_OK);
    AULA_CHECK_STATUS(aula_aec_process_near(
        aec, (aula_bytes){(const uint8_t *)near_end, sizeof(near_end)}, &output),
        AULA_STATUS_OK);
    AULA_CHECK(output.length == sizeof(cleaned));
    if (frame >= 250U) {
      before += energy(near_end);
      after += energy(cleaned);
    }
  }
  AULA_CHECK(after < before / 10U);
  AULA_CHECK_STATUS(aula_aec_get_status(aec, &status), AULA_STATUS_OK);
  AULA_CHECK(status.available == 1 && status.active == 1 &&
             status.delay_state == AULA_AEC_DELAY_CALIBRATED);
  aula_aec_destroy(aec);
}

int main(void) {
  test_aac_becomes_telephone_audio();
  test_damaged_aac_does_not_end_the_decoder();
  test_echo_is_reduced();
  return aula_test_result("test_native_audio");
}
