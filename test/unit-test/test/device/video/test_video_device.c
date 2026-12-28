/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Adafruit Industries
 * SPDX-License-Identifier: MIT
 */
#include "unity.h"

TEST_SOURCE_FILE("video_device.c")

#define VIDEO_DEVICE_TEST_FIXTURE
#include "video_device_test.h"

void tud_video_frame_xfer_abort_cb(uint_fast8_t ctl, uint_fast8_t stream) {
  (void)ctl;
  (void)stream;
  aborted++;
  resubmit_from_callback();
}

void setUp(void) {
  video_test_setup();
}
void tearDown(void) {
  video_test_teardown();
}

void test_video_idle_recommit_does_not_notify_or_touch_endpoint(void) {
  commit();
  TEST_ASSERT_EQUAL(0, completed);
  TEST_ASSERT_EQUAL(0, aborted);
  TEST_ASSERT_EQUAL(0, submitted);
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
}

void test_video_recommit_drains_payload_before_releasing_frame(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  uint8_t queued[64];
  memcpy(queued, payload, payload_length);
  const uint8_t old_fid = payload[1] & 1;
  commit();
  TEST_ASSERT_TRUE(claimed);
  TEST_ASSERT_EQUAL_UINT8_ARRAY(queued, payload, payload_length);
  TEST_ASSERT_EQUAL(0, completed);
  TEST_ASSERT_EQUAL(0, aborted);
  TEST_ASSERT_FALSE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));

  // The core clears its claim before dispatching the queued completion. Even
  // in that window, the class must not accept a newer application frame.
  claimed = false;
  TEST_ASSERT_FALSE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x81, XFER_RESULT_SUCCESS, payload_length));
  TEST_ASSERT_EQUAL(0, completed);
  TEST_ASSERT_EQUAL(1, aborted);
  TEST_ASSERT_EQUAL(1, submitted); // no more payloads from the aborted frame
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  TEST_ASSERT_NOT_EQUAL(old_fid, payload[1] & 1);
}

void test_video_repeated_commits_release_old_frame_once(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  commit();
  commit();
  claimed = false;
  TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x81, XFER_RESULT_SUCCESS, payload_length));
  TEST_ASSERT_EQUAL(0, completed);
  TEST_ASSERT_EQUAL(1, aborted);
  TEST_ASSERT_EQUAL(1, submitted);
}

void test_video_recommit_with_final_payload_completes_normally(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  for (unsigned i = 0; i < sizeof(frame) && !(payload[1] & 2); ++i) {
    claimed = false;
    TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x81, XFER_RESULT_SUCCESS, payload_length));
  }
  TEST_ASSERT_TRUE(payload[1] & 2); // EOF payload is queued, not completed yet
  commit();
  TEST_ASSERT_EQUAL(0, completed);
  TEST_ASSERT_FALSE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  claimed = false;
  TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x81, XFER_RESULT_SUCCESS, payload_length));
  TEST_ASSERT_EQUAL(1, completed);
  TEST_ASSERT_EQUAL(0, aborted);
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
}

void test_video_normal_frame_still_completes_once(void) {
  deliver_frame();
  TEST_ASSERT_EQUAL(0, aborted);
  TEST_ASSERT_GREATER_THAN(1, submitted);
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
}

void test_video_rejected_commit_keeps_sending_existing_frame(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  accept_commit = false;
  commit();
  claimed = false;
  TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x81, XFER_RESULT_SUCCESS, payload_length));
  TEST_ASSERT_EQUAL(0, completed);
  TEST_ASSERT_EQUAL(0, aborted);
  TEST_ASSERT_EQUAL(2, submitted);
}

void test_video_refused_initial_payload_leaves_frame_with_caller(void) {
  refuse_xfer = true;
  TEST_ASSERT_FALSE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  commit();
  TEST_ASSERT_EQUAL(0, completed);
  TEST_ASSERT_EQUAL(0, aborted);
  refuse_xfer = false;
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  TEST_ASSERT_EQUAL(1, submitted);
}

void test_video_refused_continuation_releases_accepted_frame(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  claimed     = false;
  refuse_xfer = true;
  TEST_ASSERT_FALSE(videod_xfer_cb(0, 0x81, XFER_RESULT_SUCCESS, payload_length));
  TEST_ASSERT_EQUAL(1, aborted);
  TEST_ASSERT_EQUAL(0, completed);
  commit();
  refuse_xfer = false;
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
}

void test_video_failed_continuation_claim_releases_accepted_frame(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  claimed      = false;
  refuse_claim = true;
  TEST_ASSERT_FALSE(videod_xfer_cb(0, 0x81, XFER_RESULT_SUCCESS, payload_length));
  TEST_ASSERT_EQUAL(1, aborted);
  TEST_ASSERT_EQUAL(0, completed);
  commit();
  refuse_claim = false;
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
}

void test_video_failed_payload_aborts_instead_of_continuing(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  claimed = false;
  TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x81, XFER_RESULT_FAILED, 0));
  TEST_ASSERT_EQUAL(1, aborted);
  TEST_ASSERT_EQUAL(0, completed);
  TEST_ASSERT_EQUAL(1, submitted);
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
}

void test_video_halt_releases_frame_without_completion(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  endpoint_halt(true);
  TEST_ASSERT_EQUAL(1, aborted);
  TEST_ASSERT_EQUAL(0, completed);
  TEST_ASSERT_FALSE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  commit();
  endpoint_halt(false);
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  TEST_ASSERT_EQUAL(1, aborted);
}

void test_video_halt_ignores_already_queued_completion(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  endpoint_halt(true);
  claimed = false;
  TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x81, XFER_RESULT_SUCCESS, payload_length));
  TEST_ASSERT_EQUAL(1, aborted);
  TEST_ASSERT_EQUAL(0, completed);
  TEST_ASSERT_EQUAL(1, submitted);
  TEST_ASSERT_FALSE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  endpoint_halt(false);
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
}

void test_video_clear_on_nonhalted_endpoint_keeps_pending_payload(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  uint8_t queued[64];
  memcpy(queued, payload, payload_length);
  endpoint_halt(false);
  TEST_ASSERT_TRUE(claimed);
  TEST_ASSERT_EQUAL_UINT8_ARRAY(queued, payload, payload_length);
  TEST_ASSERT_EQUAL(0, aborted);
  TEST_ASSERT_FALSE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  claimed = false;
  TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x81, XFER_RESULT_SUCCESS, payload_length));
  TEST_ASSERT_EQUAL(2, submitted);
}

void test_video_rejected_commit_keeps_payload_size(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  const uint16_t committed_length = payload_length;
  accept_commit                   = false;
  commit_interval(10000000);
  claimed = false;
  TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x81, XFER_RESULT_SUCCESS, payload_length));
  TEST_ASSERT_EQUAL(committed_length, payload_length);

  // The same COMMIT, accepted, sizes the payloads of the next frame.
  accept_commit = true;
  commit_interval(10000000);
  claimed = false;
  TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x81, XFER_RESULT_SUCCESS, payload_length));
  TEST_ASSERT_EQUAL(1, aborted);
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  TEST_ASSERT_NOT_EQUAL(committed_length, payload_length);
}

// #4427: the values of a COMMIT the application rejects are not stored.
void test_video_rejected_commit_keeps_committed_values(void) {
  accept_commit = false;
  commit_interval(10000000);
  video_probe_and_commit_control_t committed = vs_get_cur(1, VIDEO_VS_CTL_COMMIT);
  TEST_ASSERT_EQUAL_UINT32(1000000, committed.dwFrameInterval);
  TEST_ASSERT_EQUAL_UINT32(8, committed.dwMaxPayloadTransferSize);

  accept_commit = true;
  commit_interval(10000000);
  committed = vs_get_cur(1, VIDEO_VS_CTL_COMMIT);
  TEST_ASSERT_EQUAL_UINT32(10000000, committed.dwFrameInterval);
  TEST_ASSERT_EQUAL_UINT32(3, committed.dwMaxPayloadTransferSize);
}

// A host probes the settings it then commits. Rejecting that COMMIT keeps the last accepted settings: the PROBE before
// it must not have replaced them, while PROBE still reports what was probed.
void test_video_rejected_commit_after_probe_keeps_committed_values(void) {
  accept_commit = true;
  commit_interval(10000000);

  TEST_ASSERT_TRUE(vs_set_cur(1, VIDEO_VS_CTL_PROBE, 1000000));
  accept_commit = false;
  commit_interval(1000000);

  video_probe_and_commit_control_t committed = vs_get_cur(1, VIDEO_VS_CTL_COMMIT);
  TEST_ASSERT_EQUAL_UINT32(10000000, committed.dwFrameInterval);
  TEST_ASSERT_EQUAL_UINT32(3, committed.dwMaxPayloadTransferSize);
  TEST_ASSERT_EQUAL_UINT32(1000000, vs_get_cur(1, VIDEO_VS_CTL_PROBE).dwFrameInterval);
}

// usbd ignores the class result for both SET and CLEAR_FEATURE(ENDPOINT_HALT); only the SET_FEATURE
// return shows endpoint ownership.
void test_video_set_halt_reports_endpoint_ownership(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  // A halt of an endpoint no stream owns is not handled and aborts nothing.
  TEST_ASSERT_FALSE(endpoint_request(true, 0x82));
  (void)endpoint_request(false, 0x82);
  TEST_ASSERT_EQUAL(0, aborted);
  TEST_ASSERT_EQUAL(0, completed);
  claimed = false;
  TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x81, XFER_RESULT_SUCCESS, payload_length));
  TEST_ASSERT_EQUAL(2, submitted);

  TEST_ASSERT_TRUE(endpoint_request(true, 0x81));
  TEST_ASSERT_EQUAL(1, aborted);
  (void)endpoint_request(false, 0x81);
  TEST_ASSERT_EQUAL(1, aborted);
  TEST_ASSERT_EQUAL(0, completed);
}

void test_video_refused_initial_payload_keeps_frame_id_sequence(void) {
  deliver_frame();
  const uint8_t last_fid = payload[1] & 1;
  refuse_xfer            = true;
  TEST_ASSERT_FALSE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  refuse_xfer = false;
  // Retried without a COMMIT, which would reset the header.
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  TEST_ASSERT_NOT_EQUAL(last_fid, payload[1] & 1);
  TEST_ASSERT_EQUAL(0, aborted);
}

void test_video_recommit_releases_frame_whose_completion_was_dropped(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  const uint8_t fid = payload[1] & 1;
  // A full event queue drops the completion; usbd then clears BUSY and CLAIMED.
  claimed = false;
  TEST_ASSERT_FALSE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  commit();
  TEST_ASSERT_FALSE(claimed);
  TEST_ASSERT_EQUAL(1, aborted);
  TEST_ASSERT_EQUAL(0, completed);
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  TEST_ASSERT_EQUAL(2, submitted);
  TEST_ASSERT_NOT_EQUAL(fid, payload[1] & 1);
}

// COMMIT is parsed only on setting 0 (see open_iso_stream()), where ISO_ALLOC keeps the endpoint
// but tud_video_n_streaming() is false. tud_video_n_frame_xfer() still accepts a frame there, which
// a compliant application does not queue; this pins only that COMMIT drains such a frame.
void test_video_iso_recommit_on_setting_0_drains_payload_before_releasing_frame(void) {
  open_iso_stream();
  TEST_ASSERT_FALSE(tud_video_n_streaming(0, 0));
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  uint8_t queued[64];
  memcpy(queued, payload, payload_length);
  commit();
  TEST_ASSERT_EQUAL_UINT8_ARRAY(queued, payload, payload_length);
  TEST_ASSERT_EQUAL(0, aborted);
  TEST_ASSERT_FALSE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));

  claimed = false;
  TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x81, XFER_RESULT_SUCCESS, payload_length));
  TEST_ASSERT_EQUAL(1, aborted);
  TEST_ASSERT_EQUAL(0, completed);
  TEST_ASSERT_EQUAL(1, submitted);
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
}

// #4434: alternate setting 1 has no VS header; PROBE and COMMIT must parse the header of setting 0
// instead of walking off the endpoint descriptor. The lock watchdog fails a hang.
void test_video_iso_probe_and_commit_on_setting_1_return(void) {
  open_iso_stream();
  set_interface(1);
  TEST_ASSERT_TRUE(tud_video_n_streaming(0, 0));
  TEST_ASSERT_TRUE(vs_set_cur(1, VIDEO_VS_CTL_PROBE, 10000000));
  video_probe_and_commit_control_t probe = vs_get_cur(1, VIDEO_VS_CTL_PROBE);
  TEST_ASSERT_EQUAL_UINT8(1, probe.bFormatIndex);
  TEST_ASSERT_EQUAL_UINT8(1, probe.bFrameIndex);
  TEST_ASSERT_EQUAL_UINT32(10000000, probe.dwFrameInterval);
  TEST_ASSERT_EQUAL_UINT32(512, probe.dwMaxVideoFrameSize);
  TEST_ASSERT_EQUAL_UINT32(3, probe.dwMaxPayloadTransferSize);
  commit_interval(10000000);
  TEST_ASSERT_EQUAL_UINT32(10000000, vs_get_cur(1, VIDEO_VS_CTL_COMMIT).dwFrameInterval);

  // GET_INTERFACE still reports the current setting.
  tusb_control_request_t request = {.bmRequestType = 0x81,
                                    .bRequest      = TUSB_REQ_GET_INTERFACE,
                                    .wIndex        = 1,
                                    .wLength       = 1};
  TEST_ASSERT_TRUE(videod_control_xfer_cb(0, CONTROL_STAGE_SETUP, &request));
  TEST_ASSERT_EQUAL_UINT8(1, control_in[0]);
}

// Alternate setting 0 stops an isochronous stream and resets the negotiation, but the COMMIT the application accepted
// is still what GET_CUR(COMMIT) reports.
void test_video_iso_stop_keeps_accepted_commit(void) {
  open_iso_stream();
  commit_interval(10000000);
  set_interface(1);
  TEST_ASSERT_TRUE(tud_video_n_streaming(0, 0));
  set_interface(0);
  TEST_ASSERT_FALSE(tud_video_n_streaming(0, 0));

  video_probe_and_commit_control_t committed = vs_get_cur(1, VIDEO_VS_CTL_COMMIT);
  TEST_ASSERT_EQUAL_UINT32(10000000, committed.dwFrameInterval);
  TEST_ASSERT_EQUAL_UINT32(3, committed.dwMaxPayloadTransferSize);
}

// A GET request is device-to-host (UVC 1.5 4.1). An OUT GET_CUR(COMMIT) is refused before its data stage is armed,
// which would write host data into the committed settings.
void test_video_out_get_cur_is_refused(void) {
  commit_interval(10000000);
  tusb_control_request_t request = {.bmRequestType = 0x21,
                                    .bRequest      = VIDEO_REQUEST_GET_CUR,
                                    .wValue        = (uint16_t)(VIDEO_VS_CTL_COMMIT << 8),
                                    .wIndex        = 1,
                                    .wLength       = sizeof(video_probe_and_commit_control_t)};
  control_buffer = NULL;
  TEST_ASSERT_FALSE(videod_control_xfer_cb(0, CONTROL_STAGE_SETUP, &request));
  TEST_ASSERT_NULL(control_buffer);
  TEST_ASSERT_EQUAL_UINT32(10000000, vs_get_cur(1, VIDEO_VS_CTL_COMMIT).dwFrameInterval);
}

// #4434: a descriptor with bLength 0 ends the descriptor walks instead of spinning on it.
void test_video_zero_length_descriptor_fails_open(void) {
  static video_fixture_t malformed;
  videod_reset(0);
  malformed                = descriptor;
  malformed.format.bLength = 0;
  TEST_ASSERT_EQUAL(0, videod_open(0, &malformed.vc, sizeof(malformed)));
}

// #4426: with one VC carrying two VS, every payload of stream 1, the first included, is built in
// stream 1's buffer and leaves stream 0's in-flight payload alone.
void test_video_second_stream_of_one_vc_uses_its_own_buffer(void) {
  open_two_streams();
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  TEST_ASSERT_EQUAL_HEX8(0x81, payload_ep);
  uint8_t *const stream0 = payload;
  uint8_t        queued[64];
  uint16_t const queued_length = payload_length;
  memcpy(queued, payload, payload_length);

  claimed = false; // the stub models one endpoint claim; stream 1 has its own endpoint
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 1, frame, sizeof(frame)));
  TEST_ASSERT_EQUAL_HEX8(0x82, payload_ep);
  uint8_t *const first = payload;
  TEST_ASSERT_TRUE(first != stream0);
  TEST_ASSERT_EQUAL_UINT8_ARRAY(queued, stream0, queued_length);

  claimed = false;
  TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x82, XFER_RESULT_SUCCESS, payload_length));
  TEST_ASSERT_EQUAL_HEX8(0x82, payload_ep);
  TEST_ASSERT_EQUAL_PTR(first, payload);
  TEST_ASSERT_FALSE(payload[1] & 2); // the frame is not finished yet
}

// #4428: Linux uvcvideo selects setting 0 each time it binds, here with a payload its last stream left queued. The
// payload drains as after a COMMIT, whether the host still reads it or its completion is queued behind SET_INTERFACE.
void test_video_set_interface_drains_queued_payload(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  unsigned const opened_before = opened;
  set_interface(0);
  TEST_ASSERT_EQUAL(opened_before, opened);
  TEST_ASSERT_EQUAL(0, toggle_resets); // some DCDs drop the payload
  TEST_ASSERT_EQUAL(0, aborted + completed);
  TEST_ASSERT_FALSE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));

  commit(); // the host may start the next stream before the payload drained
  resubmit_frame = frame;
  resubmit_size  = sizeof(frame);
  claimed        = false;
  TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x81, XFER_RESULT_SUCCESS, payload_length));
  TEST_ASSERT_EQUAL(1, aborted);
  TEST_ASSERT_EQUAL(0, completed);
  TEST_ASSERT_TRUE(resubmitted);
  TEST_ASSERT_EQUAL(2, submitted); // the next frame's first payload, nothing more of the aborted one
}

// The host may discard the queued payload as a retry (USB 2.0 8.6.4), so the frame is aborted even if it was the last.
void test_video_set_interface_aborts_frame_with_final_payload_queued(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, 2));
  set_interface(0);
  commit();
  claimed = false;
  TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x81, XFER_RESULT_SUCCESS, payload_length));
  TEST_ASSERT_EQUAL(1, aborted);
  TEST_ASSERT_EQUAL(0, completed);
}

void test_video_set_interface_releases_frame_whose_completion_was_lost(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  claimed = false; // the completion was dropped
  set_interface(0);
  TEST_ASSERT_EQUAL(1, toggle_resets);
  TEST_ASSERT_EQUAL(1, aborted);
  deliver_frame();

  // The same while the frame already waits for its payload to drain
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  set_interface(0);
  TEST_ASSERT_EQUAL(1, aborted);
  claimed = false;
  set_interface(0);
  TEST_ASSERT_EQUAL(2, aborted);
  deliver_frame();

  // and for a COMMIT
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  set_interface(0);
  claimed = false;
  commit();
  TEST_ASSERT_EQUAL(3, aborted);
  deliver_frame();
}

// The host tells the aborted frame's last payload from the next frame by the FID, also if it drains before the COMMIT.
void test_video_commit_after_aborted_frame_toggles_fid(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  uint8_t const fid = payload[1] & 1;
  set_interface(0);
  claimed = false;
  TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x81, XFER_RESULT_SUCCESS, payload_length));
  TEST_ASSERT_EQUAL(1, aborted);
  commit();
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  TEST_ASSERT_NOT_EQUAL(fid, payload[1] & 1);
}

// A SuperSpeed host does not accept a payload with the old sequence number.
void test_video_set_interface_resets_sequence_of_queued_payload_at_super_speed(void) {
  speed = TUSB_SPEED_SUPER;
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  set_interface(0);
  TEST_ASSERT_EQUAL(1, toggle_resets);
  TEST_ASSERT_EQUAL(0, aborted);
}

void test_video_set_interface_without_a_frame_resets_toggle(void) {
  unsigned const opened_before = opened;
  set_interface(0);
  TEST_ASSERT_EQUAL(opened_before, opened);
  TEST_ASSERT_EQUAL(1, toggle_resets);
  TEST_ASSERT_EQUAL(0, aborted + completed);
  deliver_frame();
}

void test_video_set_interface_leaves_other_stream_alone(void) {
  open_two_streams();
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  claimed = false; // the stub models one endpoint claim; stream 1 has its own endpoint
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 1, frame, sizeof(frame)));
  set_interface_itf(1, 0);

  claimed = false;
  TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x82, XFER_RESULT_SUCCESS, payload_length));
  TEST_ASSERT_EQUAL(3, submitted);
  TEST_ASSERT_EQUAL_HEX8(0x82, payload_ep);
  TEST_ASSERT_EQUAL(0, aborted);
  TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x81, XFER_RESULT_SUCCESS, payload_length));
  TEST_ASSERT_EQUAL(3, submitted);
  TEST_ASSERT_EQUAL(1, aborted);
}

// The setting does not exist: the host keeps the one it has, and so does the frame.
void test_video_refused_set_interface_keeps_frame(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  tusb_control_request_t request = {.bmRequestType = 0x01,
                                    .bRequest      = TUSB_REQ_SET_INTERFACE,
                                    .wValue        = 5,
                                    .wIndex        = 1};
  TEST_ASSERT_FALSE(videod_control_xfer_cb(0, CONTROL_STAGE_SETUP, &request));
  claimed = false;
  TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x81, XFER_RESULT_SUCCESS, payload_length));
  TEST_ASSERT_EQUAL(2, submitted);
  TEST_ASSERT_EQUAL(0, aborted);

  // also a frame whose completion was lost, until a setting is accepted
  claimed = false;
  TEST_ASSERT_FALSE(videod_control_xfer_cb(0, CONTROL_STAGE_SETUP, &request));
  TEST_ASSERT_EQUAL(0, aborted);
  set_interface(0);
  TEST_ASSERT_EQUAL(1, aborted);
  deliver_frame();
}

// Built with a real mutex (TUP_MCU_MULTIPLE_CORE): a release callback run under the class lock
// spins on it until the fixture's lock watchdog fails the test.
void test_video_release_callbacks_may_submit_next_frame(void) {
  static uint8_t next[2] = {0x11, 0x22};
  resubmit_frame         = next;
  resubmit_size          = sizeof(next);
  deliver_frame();
  // The shorter frame starts from its own first byte, not the finished frame's offset.
  TEST_ASSERT_TRUE(resubmitted);
  uint8_t const hdr_len = payload[0];
  TEST_ASSERT_EQUAL(hdr_len + sizeof(next), payload_length);
  TEST_ASSERT_EQUAL_UINT8_ARRAY(next, &payload[hdr_len], sizeof(next));
  TEST_ASSERT_TRUE(payload[1] & 2);

  resubmit_frame = frame;
  resubmit_size  = sizeof(frame);
  resubmitted    = false;
  claimed        = false;
  TEST_ASSERT_TRUE(videod_xfer_cb(0, 0x81, XFER_RESULT_FAILED, 0));
  TEST_ASSERT_EQUAL(1, aborted);
  TEST_ASSERT_TRUE(resubmitted);
  TEST_ASSERT_EQUAL_UINT8_ARRAY(frame, &payload[hdr_len], payload_length - hdr_len);
  TEST_ASSERT_FALSE(payload[1] & 2);
}

void test_video_halt_abort_callback_may_submit(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  resubmit_frame = frame;
  resubmit_size  = sizeof(frame);
  endpoint_halt(true);
  TEST_ASSERT_EQUAL(1, aborted);
  TEST_ASSERT_NULL(resubmit_frame);
  TEST_ASSERT_FALSE(resubmitted); // refused while the endpoint is halted
}

void test_video_recommit_abort_callback_may_submit(void) {
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  claimed        = false; // the completion was dropped
  resubmit_frame = frame;
  resubmit_size  = sizeof(frame);
  commit();
  TEST_ASSERT_EQUAL(1, aborted);
  TEST_ASSERT_TRUE(resubmitted);
  TEST_ASSERT_EQUAL(2, submitted);
}

// UVC 1.5 4.3.1.1.1: COMMIT stalls an unsupported state. A frame interval left to negotiate (here with a
// continuous range to pick from) fails the COMMIT even with a usable dwMaxPayloadTransferSize.
void test_video_commit_rejects_unresolved_parameters(void) {
  in_commit = true;
  TEST_ASSERT_FALSE(vs_set_cur(1, VIDEO_VS_CTL_COMMIT, 0));
  in_commit = false;

  // the earlier COMMIT (100 ms frames) still sizes the payloads
  TEST_ASSERT_TRUE(tud_video_n_frame_xfer(0, 0, frame, sizeof(frame)));
  TEST_ASSERT_EQUAL(8, payload_length);
}

// A zero-size frame resolves every field but sizes the payload to its header alone, which carries no frame data.
void test_video_commit_rejects_payload_no_larger_than_header(void) {
  static video_fixture_t empty_frame;
  empty_frame              = descriptor;
  empty_frame.frame.wWidth = 0;
  videod_reset(0);
  TEST_ASSERT_EQUAL(sizeof(empty_frame), videod_open(0, &empty_frame.vc, sizeof(empty_frame)));
  in_commit = true;
  TEST_ASSERT_FALSE(vs_set_cur(1, VIDEO_VS_CTL_COMMIT, 1000000));
  in_commit = false;
}

// The VideoControl notification endpoint follows the entity descriptors, with its class-specific descriptor after it
typedef struct TU_ATTR_PACKED {
  uint8_t              vc[offsetof(video_fixture_t, vs)];
  tusb_desc_endpoint_t notif;
  uint8_t              cs_notif[5];
  uint8_t              vs[sizeof(video_fixture_t) - offsetof(video_fixture_t, vs)];
} video_notif_fixture_t;

static video_notif_fixture_t notif_descriptor;

static uint16_t open_notif(uint8_t notif_len, uint8_t notif_type) {
  video_notif_fixture_t *d = &notif_descriptor;
  memcpy(d->vc, &descriptor, sizeof(d->vc));
  ((tusb_desc_interface_t *)d->vc)->bNumEndpoints = 1;
  d->notif = (tusb_desc_endpoint_t){.bLength          = notif_len,
                                    .bDescriptorType  = notif_type,
                                    .bEndpointAddress = 0x83,
                                    .bmAttributes     = {.xfer = TUSB_XFER_INTERRUPT},
                                    .wMaxPacketSize   = 16,
                                    .bInterval        = 1};
  const uint8_t cs_notif[] = {sizeof(d->cs_notif), TUSB_DESC_CS_ENDPOINT, VIDEO_CS_EP_INTERRUPT, U16_TO_U8S_LE(16)};
  memcpy(d->cs_notif, cs_notif, sizeof(cs_notif));
  memcpy(d->vs, (const uint8_t *)&descriptor + offsetof(video_fixture_t, vs), sizeof(d->vs));
  videod_reset(0);
  return videod_open(0, (const tusb_desc_interface_t *)d, sizeof(*d));
}

void test_video_notification_endpoint_opens_and_reopens(void) {
  TEST_ASSERT_EQUAL(sizeof(notif_descriptor), open_notif(sizeof(tusb_desc_endpoint_t), TUSB_DESC_ENDPOINT));
  opened_ep = closed_ep = 0;
  set_interface_itf(0, 0);
  TEST_ASSERT_EQUAL_HEX8(0x83, closed_ep);
  TEST_ASSERT_EQUAL_HEX8(0x83, opened_ep);
}

// a declared notification endpoint that is missing is not taken from the streaming interface
void test_video_missing_notification_endpoint_fails_open(void) {
  opened_ep = 0;
  TEST_ASSERT_EQUAL(0, open_notif(sizeof(tusb_desc_endpoint_t), TUSB_DESC_CS_ENDPOINT));
  TEST_ASSERT_EQUAL_HEX8(0, opened_ep);
}

// shorter than an endpoint descriptor: its fields would be read from the next one
void test_video_short_notification_endpoint_fails_open(void) {
  opened_ep = 0;
  TEST_ASSERT_EQUAL(0, open_notif(sizeof(tusb_desc_endpoint_t) - 1, TUSB_DESC_ENDPOINT));
  TEST_ASSERT_EQUAL_HEX8(0, opened_ep);
}
