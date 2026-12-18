find_package(Qt6 REQUIRED COMPONENTS Test)

qt_add_executable(test_models
    test_models.cpp
    ${CMAKE_SOURCE_DIR}/src/model/MessageModel.cpp
    ${CMAKE_SOURCE_DIR}/src/util/HtmlSanitizer.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MediaTicketCache.cpp
    ${CMAKE_SOURCE_DIR}/src/model/ThreadFilterModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/RoomListModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/MemberListModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/ServerListModel.cpp
    ${CMAKE_SOURCE_DIR}/src/util/MarkdownParser.cpp
    ${CMAKE_SOURCE_DIR}/src/util/MentionRenderer.cpp
    ${CMAKE_SOURCE_DIR}/src/util/PermissionMath.cpp
    ${CMAKE_SOURCE_DIR}/src/util/SearchParser.cpp
)

target_include_directories(test_models PRIVATE ${CMAKE_SOURCE_DIR}/src)
# The /members rebuild guard reads MemberListModel.cpp and net/MemberJson.h to
# check that every content key the model reads is named in the rebuild.
target_compile_definitions(test_models PRIVATE
    BSFCHAT_SRC_DIR="${CMAKE_SOURCE_DIR}/src")

target_link_libraries(test_models PRIVATE
    bsfchat_protocol
    Qt6::Core Qt6::Test
)

add_test(NAME test_models COMMAND test_models)

# --profile <name> namespace resolution (multi-instance support). Pure
# logic: no GUI app is constructed, because launching bsfchat-app on a dev
# Mac sets off macOS permission dialogs.
qt_add_executable(test_profile
    test_profile.cpp
    ${CMAKE_SOURCE_DIR}/src/core/AppProfile.cpp
)
target_include_directories(test_profile PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_profile PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_profile COMMAND test_profile)

# Profile/nickname reply parsing. The regression it guards is a server
# answering a bare `null` for an account with no display name and no picture,
# which threw out of nlohmann's value() and into an empty catch — no signal, no
# log, callers waiting forever. Header-only, so no server and no GUI app.
qt_add_executable(test_reply_fields
    test_reply_fields.cpp
)
target_include_directories(test_reply_fields PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_reply_fields PRIVATE
    bsfchat_protocol
    Qt6::Core Qt6::Test
)
add_test(NAME test_reply_fields COMMAND test_reply_fields)

# sed-style composer edits (`s/teh/the/`): which texts count as a command, the
# escapes and flags, and the regex guards. Header-only, no GUI app.
qt_add_executable(test_sed_edit test_sed_edit.cpp)
target_include_directories(test_sed_edit PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_sed_edit PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_sed_edit COMMAND test_sed_edit)

# Android share target (M-4): content:// from another app only, never a path
# inside our own storage. Header-only.
qt_add_executable(test_share_policy test_share_policy.cpp)
target_include_directories(test_share_policy PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_share_policy PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_share_policy COMMAND test_share_policy)

# bsfchat://invite links: what may be prefilled into Add server. Header-only.
qt_add_executable(test_invite_link test_invite_link.cpp)
target_include_directories(test_invite_link PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_invite_link PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_invite_link COMMAND test_invite_link)

# Startup-cost path: the persisted sync token + room snapshot that lets a
# launch skip the server's initial /sync, and the retry schedule that keeps a
# downed server from being dialled every 5s forever. Both are deliberately
# free of the event loop and the network, so this needs no server.
qt_add_executable(test_sync_resume
    test_sync_resume.cpp
    ${CMAKE_SOURCE_DIR}/src/store/LocalCache.cpp
    ${CMAKE_SOURCE_DIR}/src/net/SyncBackoff.cpp
)
target_include_directories(test_sync_resume PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_sync_resume PRIVATE
    bsfchat_protocol
    Qt6::Core Qt6::Sql Qt6::Test
)
add_test(NAME test_sync_resume COMMAND test_sync_resume)

# Voice join/leave lifecycle — the VoiceSession state machine plus the two
# pure helpers the join path leans on (roster reconciliation, start
# refusal) and the transport selector call joinVoiceChannel now makes.
#
# This is the seam Phase 0 of the September plan calls for: no server, no
# libdatachannel, no audio device, no GUI. VoiceSession reaches the network
# through signals and the transport through std::function hooks, so the
# test substitutes a recording fake for both. Before it, the entire join
# path had zero coverage.
qt_add_executable(test_voice_lifecycle
    test_voice_lifecycle.cpp
    ${CMAKE_SOURCE_DIR}/src/net/VoiceSession.cpp
    ${CMAKE_SOURCE_DIR}/src/voice/VoiceTransportSelector.cpp
)
target_include_directories(test_voice_lifecycle PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_voice_lifecycle PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_voice_lifecycle COMMAND test_voice_lifecycle)

# Push-to-talk key edges (audit 2 V2-2): real press/release, auto-repeat
# swallowed, modifiers matched on the opening edge only.
qt_add_executable(test_ptt_keys
    test_ptt_keys.cpp
    ${CMAKE_SOURCE_DIR}/src/net/PttKeyFilter.cpp
)
target_include_directories(test_ptt_keys PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_ptt_keys PRIVATE Qt6::Core Qt6::Gui Qt6::Test)
add_test(NAME test_ptt_keys COMMAND test_ptt_keys)

# The m.call.* wire format, both ends at once (V-C3): the builders
# VoiceEngine sends with, taken through the protocol's real sync parser,
# read back by the parser ServerConnection dispatches with. The failure
# this exists for — an answer arriving with an empty call id, silently
# discarded forever — was invisible precisely because the two ends were
# separate literal key sets in separate files.
qt_add_executable(test_call_signalling
    test_call_signalling.cpp
)
target_include_directories(test_call_signalling PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_call_signalling PRIVATE
    bsfchat_protocol
    Qt6::Core Qt6::Test
)
add_test(NAME test_call_signalling COMMAND test_call_signalling)

# Lossless-video chunk reassembly byte cap (V-7). Header-only logic.
qt_add_executable(test_lossless_reassembly
    test_lossless_reassembly.cpp
)
target_include_directories(test_lossless_reassembly PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_lossless_reassembly PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_lossless_reassembly COMMAND test_lossless_reassembly)

# Call-invite roster gate (V-8). Header-only logic.
qt_add_executable(test_voice_roster_gate
    test_voice_roster_gate.cpp
)
target_include_directories(test_voice_roster_gate PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_voice_roster_gate PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_voice_roster_gate COMMAND test_voice_roster_gate)

# Codec round-trip tests — only meaningful where a software H.264
# backend exists (openh264: macOS/Linux desktop).
if(BSFCHAT_ENABLE_VOICE AND BSFCHAT_HAVE_OPENH264)
    qt_add_executable(test_video_codec
        test_video_codec.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/VideoCodecFactory.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/FrameConverter.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/OpenH264Encoder.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/OpenH264Decoder.cpp
    )
    target_include_directories(test_video_codec PRIVATE
        ${CMAKE_SOURCE_DIR}/src ${libyuv_SOURCE_DIR}/include)
    target_compile_definitions(test_video_codec PRIVATE BSFCHAT_HAVE_OPENH264)
    target_link_libraries(test_video_codec PRIVATE
        Qt6::Core Qt6::Gui Qt6::Multimedia Qt6::Test
        yuv openh264::openh264
    )
    # Include the VideoToolbox backend on macOS so the round-trip and
    # cross-backend (VT ↔ openh264, i.e. mac ↔ linux) tests cover the
    # hardware path.
    if(APPLE AND NOT IOS)
        target_sources(test_video_codec PRIVATE
            ${CMAKE_SOURCE_DIR}/src/voice/video/MacVTEncoder.mm
            # MacVTEncoder.mm fills its pixel buffers through this.
            ${CMAKE_SOURCE_DIR}/src/voice/video/NV12Pack.cpp
            ${CMAKE_SOURCE_DIR}/src/voice/video/MacVTDecoder.mm
        )
        target_compile_definitions(test_video_codec PRIVATE BSFCHAT_HAVE_VIDEOTOOLBOX)
        target_link_libraries(test_video_codec PRIVATE
            "-framework VideoToolbox" "-framework CoreMedia" "-framework CoreVideo")
    endif()
    if(BSFCHAT_HAVE_AOM)
        target_sources(test_video_codec PRIVATE
            ${CMAKE_SOURCE_DIR}/src/voice/video/AomLosslessEncoder.cpp
            ${CMAKE_SOURCE_DIR}/src/voice/video/AomLosslessDecoder.cpp
        )
        target_compile_definitions(test_video_codec PRIVATE BSFCHAT_HAVE_AOM)
        target_link_libraries(test_video_codec PRIVATE aom)
        # Same old-style-CMake story as bsfchat-app: the aom target
        # exports no usage requirements, so consumers add its source
        # root (public headers) and build dir (generated config) by
        # hand. Missing here = "aom/aom_encoder.h not found" on CI.
        target_include_directories(test_video_codec PRIVATE
            ${libaom_SOURCE_DIR} ${libaom_BINARY_DIR})
    endif()
    add_test(NAME test_video_codec COMMAND test_video_codec)
endif()

# Video pipeline logic with no other coverage: the RTP-vs-JPEG routing
# predicates (S-1), the receive side's keyframe re-request loop (S-2),
# the RTP reorder window (S-4), the delivery-ratio estimate that feeds
# the rate controller and the control law itself (S-3), and the send
# pipeline's session rebuild / forced IDR (S-11, S-16). Needs a software
# H.264 backend for the send-pipeline cases, same condition as
# test_video_codec; the pure-logic cases would run anywhere.
if(BSFCHAT_ENABLE_VOICE AND BSFCHAT_HAVE_OPENH264)
    qt_add_executable(test_video_pipeline
        test_video_pipeline.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/VideoCodecFactory.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/FrameConverter.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/OpenH264Encoder.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/OpenH264Decoder.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/VideoRateController.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/VideoReceivePipeline.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/VideoSendPipeline.cpp
        # The "this machine cannot decode what it advertised" latch, and
        # AppProfile because it persists its hint through a QSettings
        # keyed on the profile-aware app name — which is also how the
        # test isolates itself from the real install's settings file.
        ${CMAKE_SOURCE_DIR}/src/voice/video/VideoDecodeHealth.cpp
        ${CMAKE_SOURCE_DIR}/src/core/AppProfile.cpp
    )
    # PeerCaps.h parses the caps JSON, so the routing-predicate tests
    # need the same header-only json the app builds against.
    target_include_directories(test_video_pipeline PRIVATE
        ${CMAKE_SOURCE_DIR}/src ${libyuv_SOURCE_DIR}/include
        ${nlohmann_json_SOURCE_DIR}/include)
    target_compile_definitions(test_video_pipeline PRIVATE BSFCHAT_HAVE_OPENH264)
    target_link_libraries(test_video_pipeline PRIVATE
        Qt6::Core Qt6::Gui Qt6::Multimedia Qt6::Test
        yuv openh264::openh264)
    if(APPLE AND NOT IOS)
        target_sources(test_video_pipeline PRIVATE
            ${CMAKE_SOURCE_DIR}/src/voice/video/MacVTEncoder.mm
            # MacVTEncoder.mm fills its pixel buffers through this.
            ${CMAKE_SOURCE_DIR}/src/voice/video/NV12Pack.cpp
            ${CMAKE_SOURCE_DIR}/src/voice/video/MacVTDecoder.mm
            ${CMAKE_SOURCE_DIR}/src/voice/video/LatencyCriticalActivity.mm
        )
        target_compile_definitions(test_video_pipeline PRIVATE
            BSFCHAT_HAVE_VIDEOTOOLBOX)
        target_link_libraries(test_video_pipeline PRIVATE
            "-framework VideoToolbox" "-framework CoreMedia" "-framework CoreVideo"
            "-framework Foundation")
    endif()
    if(BSFCHAT_HAVE_AOM)
        target_sources(test_video_pipeline PRIVATE
            ${CMAKE_SOURCE_DIR}/src/voice/video/AomLosslessEncoder.cpp
            ${CMAKE_SOURCE_DIR}/src/voice/video/AomLosslessDecoder.cpp
        )
        target_compile_definitions(test_video_pipeline PRIVATE BSFCHAT_HAVE_AOM)
        target_link_libraries(test_video_pipeline PRIVATE aom)
        target_include_directories(test_video_pipeline PRIVATE
            ${libaom_SOURCE_DIR} ${libaom_BINARY_DIR})
    endif()
    add_test(NAME test_video_pipeline COMMAND test_video_pipeline)
    # Encodes real frames against QTRY deadlines. RUN_SERIAL was the first
    # answer to that and it is not a sufficient one: ctest serialises this
    # against OTHER CTEST TESTS only, so a concurrent `cmake --build`, another
    # checkout's test sweep, or anything else on the machine still competes
    # for the same cores. The durable fix is in the test itself — every
    # QTRY_*_WITH_TIMEOUT there is a liveness wait with a deadline sized so
    # that only a broken pipeline can miss it (see kLivenessMs / kEncodeMs in
    # test_video_pipeline.cpp). RUN_SERIAL stays because there is nothing to
    # gain from encoding real video in parallel with itself.
    set_tests_properties(test_video_pipeline PROPERTIES RUN_SERIAL TRUE)
    # Headless: no window, no capture device, no audio.
    set_tests_properties(test_video_pipeline PROPERTIES
        TIMEOUT 120 ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# Send-side frame-rate awareness: the capture/encode instrumentation
# (VideoSendStats), frame-damage grading, knee memory and the sender
# capacity policy in VideoRateController. The controller cases are pure
# and step a fake clock; one case drives the real encode worker, hence
# the same software-H.264 condition as test_video_pipeline. Kept apart
# from that target so it does not compile the receive pipeline.
if(BSFCHAT_ENABLE_VOICE AND BSFCHAT_HAVE_OPENH264)
    qt_add_executable(test_video_send_rate
        test_video_send_rate.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/VideoCodecFactory.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/FrameConverter.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/OpenH264Encoder.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/OpenH264Decoder.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/VideoRateController.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/VideoSendPipeline.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/VideoDecodeHealth.cpp
        ${CMAKE_SOURCE_DIR}/src/core/AppProfile.cpp
    )
    target_include_directories(test_video_send_rate PRIVATE
        ${CMAKE_SOURCE_DIR}/src ${libyuv_SOURCE_DIR}/include)
    target_compile_definitions(test_video_send_rate PRIVATE BSFCHAT_HAVE_OPENH264)
    target_link_libraries(test_video_send_rate PRIVATE
        Qt6::Core Qt6::Gui Qt6::Multimedia Qt6::Test
        yuv openh264::openh264)
    if(APPLE AND NOT IOS)
        target_sources(test_video_send_rate PRIVATE
            ${CMAKE_SOURCE_DIR}/src/voice/video/MacVTEncoder.mm
            # MacVTEncoder.mm fills its pixel buffers through this.
            ${CMAKE_SOURCE_DIR}/src/voice/video/NV12Pack.cpp
            ${CMAKE_SOURCE_DIR}/src/voice/video/MacVTDecoder.mm)
        target_compile_definitions(test_video_send_rate PRIVATE
            BSFCHAT_HAVE_VIDEOTOOLBOX)
        target_link_libraries(test_video_send_rate PRIVATE
            "-framework VideoToolbox" "-framework CoreMedia" "-framework CoreVideo")
    endif()
    if(BSFCHAT_HAVE_AOM)
        target_sources(test_video_send_rate PRIVATE
            ${CMAKE_SOURCE_DIR}/src/voice/video/AomLosslessEncoder.cpp
            ${CMAKE_SOURCE_DIR}/src/voice/video/AomLosslessDecoder.cpp)
        target_compile_definitions(test_video_send_rate PRIVATE BSFCHAT_HAVE_AOM)
        target_link_libraries(test_video_send_rate PRIVATE aom)
        target_include_directories(test_video_send_rate PRIVATE
            ${libaom_SOURCE_DIR} ${libaom_BINARY_DIR})
    endif()
    add_test(NAME test_video_send_rate COMMAND test_video_send_rate)
    set_tests_properties(test_video_send_rate PROPERTIES
        TIMEOUT 120 ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# Voice receive jitter buffer: reordering, PLC on gaps, late/duplicate
# discard and uint16 sequence wraparound. Pure logic — no Qt Multimedia,
# no audio device, no network. Links opus for the decoder handle.
if(BSFCHAT_ENABLE_VOICE)
    qt_add_executable(test_jitter_buffer
        test_jitter_buffer.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/JitterBuffer.cpp
    )
    target_include_directories(test_jitter_buffer PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(test_jitter_buffer PRIVATE Qt6::Core Qt6::Test opus)
    add_test(NAME test_jitter_buffer COMMAND test_jitter_buffer)
endif()

# Thread handoff between the network side and the audio thread: FIFO
# order per producer, no loss below capacity, RemovePeer ordering, and
# the bounded-drop behaviour — asserted under real contention from four
# producer threads. Also drives a JitterBuffer from the consumer side to
# cover the "single-threaded jitter buffer, packets arrive from
# elsewhere" invariant. No audio device, no Qt Multimedia, no network.
if(BSFCHAT_ENABLE_VOICE)
    qt_add_executable(test_audio_handoff
        test_audio_handoff.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/AudioPacketQueue.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/JitterBuffer.cpp
    )
    target_include_directories(test_audio_handoff PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(test_audio_handoff PRIVATE Qt6::Core Qt6::Test opus)
    add_test(NAME test_audio_handoff COMMAND test_audio_handoff)
    set_tests_properties(test_audio_handoff PROPERTIES TIMEOUT 120)
endif()

# Voice level control: the capture AGC, the look-ahead limiter, the
# mixer that now ends in it, the volume-percentage taper and its one-time
# migration, and an Opus round trip showing the codec and jitter buffer
# preserve level. PURE DSP: synthetic buffers in, samples out. It must
# never construct a QAudioSource/QAudioSink or open any device — on a dev
# Mac each new binary that touches the microphone is a fresh macOS
# permission prompt on the owner's screen.
if(BSFCHAT_ENABLE_VOICE)
    qt_add_executable(test_voice_gain
        test_voice_gain.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/VoiceGain.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/AudioMixer.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/JitterBuffer.cpp
    )
    target_include_directories(test_voice_gain PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(test_voice_gain PRIVATE Qt6::Core Qt6::Test opus)
    add_test(NAME test_voice_gain COMMAND test_voice_gain)
endif()

# Live audio device selection: which device the voice pipeline should be
# on, given the saved preference, the current device set and what is
# already open — plus the debounce that collapses a Bluetooth connect's
# notification burst into one restart.
#
# The bug this covers is that the answer used to be computed once, at
# join, so AirPods that connected mid-call were never used even after
# macOS made them the system default. Re-deciding on every change means
# the decision has to be pure, which is also the only way to test
# "switches back when the headset reappears" on a box with no sound card.
# Header-only, no Qt Multimedia, no audio thread — so it runs everywhere,
# including builds configured without BSFCHAT_ENABLE_VOICE.
qt_add_executable(test_audio_device_policy test_audio_device_policy.cpp)
target_include_directories(test_audio_device_policy PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_audio_device_policy PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_audio_device_policy COMMAND test_audio_device_policy)

# The decidable half of the Darwin echo-cancellation work: format
# negotiation, the capture/playback ring, the AVAudioSession interruption
# state machine and the backend choice. All four are pure headers with no
# Qt Multimedia and no CoreAudio in them, so this runs on a headless CI
# box on every platform — the point being that "does it come back after a
# phone call" is exactly the case nobody will test by hand twice.
#
# The audio unit itself is NOT covered and cannot be: see the header
# comment in test_darwin_audio_backend.cpp.
qt_add_executable(test_darwin_audio_backend test_darwin_audio_backend.cpp)
target_include_directories(test_darwin_audio_backend PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_darwin_audio_backend PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_darwin_audio_backend COMMAND test_darwin_audio_backend)

# Mesh-vs-SFU transport selection. Pure logic — no transport instances,
# no libdatachannel, no LiveKit SDK, no audio device, no network — so it
# runs everywhere including builds configured without BSFCHAT_ENABLE_VOICE.
qt_add_executable(test_voice_transport
    test_voice_transport.cpp
    ${CMAKE_SOURCE_DIR}/src/voice/VoiceTransportSelector.cpp
)
target_include_directories(test_voice_transport PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_voice_transport PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_voice_transport COMMAND test_voice_transport)

# "Hide my IP address": the ICE transport-policy decision table. Pure logic —
# no libdatachannel, no TURN server, no network, no audio device — so the whole
# 2x2x2x2 of (user setting, per-share option, server allow_p2p, TURN present)
# is asserted without any of them, including the rows whose wrong answer is a
# silently-published address.
qt_add_executable(test_ip_privacy
    test_ip_privacy.cpp
    ${CMAKE_SOURCE_DIR}/src/voice/IpPrivacy.cpp
)
target_include_directories(test_ip_privacy PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_ip_privacy PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_ip_privacy COMMAND test_ip_privacy)

# The relay path against a REAL coturn, in a Docker container.
#
# The only check in this tree that can prove the privacy claim rather than the
# decision behind it: that rtc::TransportPolicy::Relay actually stops this
# machine's LAN and public addresses reaching the ICE exchange. There is no
# gatherer in a unit test, so there is nothing else that can tell a correct
# implementation from one that reports success and sends the address anyway.
#
# The TARGET always builds where voice is enabled — a test that stops compiling
# is a test that is gone — but it is only REGISTERED with ctest under
# -DBSFCHAT_RELAY_E2E=ON. It needs Docker, binds UDP ports on the host, and
# takes a few seconds, none of which belongs in the sweep run before a commit.
if(BSFCHAT_ENABLE_VOICE)
    option(BSFCHAT_RELAY_E2E
           "Register the coturn-backed relay end-to-end test with ctest" OFF)
    qt_add_executable(test_relay_e2e test_relay_e2e.cpp)
    target_include_directories(test_relay_e2e PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(test_relay_e2e PRIVATE
        Qt6::Core Qt6::Network Qt6::Test datachannel-static)
    if(BSFCHAT_RELAY_E2E)
        # The script starts coturn, exports the credentials, runs the binary and
        # tears the container down. The binary's path is a generator expression
        # rather than a guessed one, so it always exercises THIS build tree.
        add_test(NAME relay_e2e
                 COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/e2e/relay_e2e.sh)
        set_tests_properties(relay_e2e PROPERTIES
            LABELS e2e
            ENVIRONMENT "BSFCHAT_RELAY_TEST_BIN=$<TARGET_FILE:test_relay_e2e>"
            TIMEOUT 180
            # Binds fixed UDP ports and a named container; two at once collide.
            RUN_SERIAL TRUE)
    endif()
endif()

# Media-key parsing and the security labelling. Pure logic — no SDK, no
# network. The labelling tests assert the ABSENCE of an end-to-end claim,
# which is the specific mistake this project has already made once.
qt_add_executable(test_voice_encryption
    test_voice_encryption.cpp
    ${CMAKE_SOURCE_DIR}/src/voice/VoiceEncryption.cpp
    # The same scan now covers the second thing this client can overclaim —
    # whether an IP address is hidden. Same rule, same home for the wording.
    ${CMAKE_SOURCE_DIR}/src/voice/IpPrivacy.cpp
)
target_include_directories(test_voice_encryption PRIVATE ${CMAKE_SOURCE_DIR}/src)
# The labelling tests also scan the QML tree for hard-coded security
# strings — the mistake that put "DTLS · SCTP" in VoiceRoom.qml with no
# C++ behind it. Source path rather than an installed copy: the point is
# to fail on what someone just wrote, before it is built into anything.
target_compile_definitions(test_voice_encryption PRIVATE
    BSFCHAT_QML_DIR="${CMAKE_SOURCE_DIR}/qml")
target_link_libraries(test_voice_encryption PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_voice_encryption COMMAND test_voice_encryption)

# LiveKit vendoring gate. Not a transport test — there is no transport
# yet. It proves the vendored SDK compiles against our flags, links, and
# (the part that matters) that BOTH shared libraries are loadable from
# where the bundling step put them. liblivekit resolves liblivekit_ffi
# lazily at load time, so a missing ffi library otherwise links, packages
# and ships silently, exactly like aom.dll did in v0.0.42. Because this
# executable calls an exported symbol, it cannot even start unless both
# libraries are present — so that failure becomes a red test.
if(BSFCHAT_HAVE_LIVEKIT)
    qt_add_executable(test_livekit_sdk
        test_livekit_sdk.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/LiveKitSdkProbe.cpp
    )
    target_include_directories(test_livekit_sdk PRIVATE ${CMAKE_SOURCE_DIR}/src)
    # Runtime library basenames, so the test asserts co-location against
    # the same names cmake/LiveKit.cmake copies rather than a second
    # hardcoded per-platform list that could drift.
    cmake_path(GET BSFCHAT_LIVEKIT_RUNTIME FILENAME _lk_rt_name)
    cmake_path(GET BSFCHAT_LIVEKIT_FFI_RUNTIME FILENAME _lk_ffi_rt_name)
    target_compile_definitions(test_livekit_sdk PRIVATE
        BSFCHAT_HAVE_LIVEKIT
        BSFCHAT_LIVEKIT_PINNED_VERSION="${BSFCHAT_LIVEKIT_VERSION}"
        # Two macros, not one semicolon-separated string: CMake treats
        # ';' as a list separator inside target_compile_definitions and
        # would split it into two malformed -D flags.
        BSFCHAT_LIVEKIT_RUNTIME_NAME="${_lk_rt_name}"
        BSFCHAT_LIVEKIT_FFI_RUNTIME_NAME="${_lk_ffi_rt_name}")
    target_link_libraries(test_livekit_sdk PRIVATE
        Qt6::Core Qt6::Test livekit::livekit)
    bsfchat_livekit_bundle_runtime(test_livekit_sdk)
    add_test(NAME test_livekit_sdk COMMAND test_livekit_sdk)

    # PlatformAudio device-enumeration prototype. Built but NOT registered
    # as a ctest: it constructs WebRTC's Audio Device Module and reports what
    # the host actually has, so its output is machine-specific and it is a
    # diagnostic to run by hand, not a pass/fail assertion. It never calls
    # createAudioSource(), so it does not start capture or trigger a
    # microphone permission prompt.
    qt_add_executable(platform_audio_probe
        platform_audio_probe_main.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/PlatformAudioProbe.cpp
    )
    target_include_directories(platform_audio_probe PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(platform_audio_probe PRIVATE
        Qt6::Core Qt6::Multimedia livekit::livekit)
    bsfchat_livekit_bundle_runtime(platform_audio_probe)
endif()

# Update channel selection + semver precedence. Header-only logic
# (src/core/ReleaseSelection.h), so there is nothing to compile but the
# test itself: no QNetworkAccessManager, no event loop, no GitHub, and
# no dependency on BSFCHAT_ENABLE_VOICE — it runs in every configuration.
qt_add_executable(test_update_channel test_update_channel.cpp)
target_include_directories(test_update_channel PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_update_channel PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_update_channel COMMAND test_update_channel)

# Updater integrity (audit M-5): URL pinning, SHA256SUMS parsing, Ed25519
# signatures (keypairs generated in the test) and the streaming hash sink.
# OpenSSL::Crypto comes from the top-level find_package next to bsfchat-lib.
qt_add_executable(test_update_integrity
    test_update_integrity.cpp
    ${CMAKE_SOURCE_DIR}/src/core/UpdateIntegrity.cpp
)
target_include_directories(test_update_integrity PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_update_integrity PRIVATE Qt6::Core Qt6::Test OpenSSL::Crypto)
add_test(NAME test_update_integrity COMMAND test_update_integrity)

# Media-path loopback: proves H.264 AUs survive packetize → DTLS-SRTP →
# depacketize between two in-process peer connections using the exact
# handler chain production builds. No Qt, no codecs, no network.
if(BSFCHAT_ENABLE_VOICE)
    add_executable(test_media_loopback test_media_loopback.cpp)
    target_link_libraries(test_media_loopback PRIVATE LibDataChannel::LibDataChannel)
    # Not registered on Windows: GitHub's Windows runners stall the
    # loopback's UDP host-candidate binds behind the Defender firewall
    # and the run times out (build still compiles the test). Run it
    # manually on real Windows machines.
    if(NOT WIN32)
        add_test(NAME test_media_loopback COMMAND test_media_loopback)
        # Real sockets, real DTLS handshakes and wall-clock deadlines: under
        # `ctest -j4` on a loaded CI runner this timed out twice in one day
        # (rc.11). Serial, so it never competes with the video pipeline test.
        #
        # RUN_SERIAL was never going to be enough on its own, and is worth
        # even less here than elsewhere: ctest only holds off other CTEST
        # jobs, and this test is EXCLUDED from CI entirely (`-E
        # test_media_loopback` in .github/workflows/ci.yml, both the Release
        # and the asan job, for the hosted-runner ICE stall). So the only
        # place it ever runs is a developer machine, which is exactly the
        # environment RUN_SERIAL cannot speak for — a concurrent build or a
        # second agent's sweep is invisible to it. The waits inside the test
        # are what had to change; see kSetupWait there.
        set_tests_properties(test_media_loopback PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE)
    endif()
endif()

# Teardown safety for PeerConnectionManager (V-C2 / S-6): two real
# managers over an in-process loopback, destroyed while audio, JPEG and
# RTP video are in flight. Meant to be run under ASan+UBSan, where a late
# libdatachannel callback into the freed object is a hard failure rather
# than a coin flip — see the header of the test for the build line.
# Registered as a plain ctest too, where it still catches a teardown that
# crashes or hangs outright.
if(BSFCHAT_ENABLE_VOICE)
    qt_add_executable(test_voice_teardown
        test_voice_teardown.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/PeerConnectionManager.cpp
    )
    target_include_directories(test_voice_teardown PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(test_voice_teardown PRIVATE
        bsfchat_protocol
        Qt6::Core Qt6::Test LibDataChannel::LibDataChannel)
    # Same reason test_media_loopback is not registered on Windows: the
    # runners stall loopback UDP host-candidate binds behind Defender.
    if(NOT WIN32)
        add_test(NAME test_voice_teardown COMMAND test_voice_teardown)
        set_tests_properties(test_voice_teardown PROPERTIES TIMEOUT 180)
    endif()
endif()

# libdatachannel's H.264 depacketizer as patched by
# cmake/patch-libdatachannel.cmake (V-6): a malformed packet drops one
# frame instead of stalling the track, and the buffer is bounded.
if(BSFCHAT_ENABLE_VOICE)
    qt_add_executable(test_rtp_depacketizer
        test_rtp_depacketizer.cpp
    )
    target_link_libraries(test_rtp_depacketizer PRIVATE
        Qt6::Core Qt6::Test LibDataChannel::LibDataChannel)
    add_test(NAME test_rtp_depacketizer COMMAND test_rtp_depacketizer)
endif()

# RTP video RECEPTION between two real PeerConnectionManagers (S-16).
# test_media_loopback proves the handler chain packetizes and
# depacketizes; it uses a single m-line, which silently skips
# libdatachannel's SSRC demultiplexer. This one runs the production
# two-m-line setup and asserts that videoFrameReceived actually fires on
# the far side, in both directions, on both streams.
if(BSFCHAT_ENABLE_VOICE)
    qt_add_executable(test_video_rtp_loopback
        test_video_rtp_loopback.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/PeerConnectionManager.cpp
    )
    target_include_directories(test_video_rtp_loopback PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(test_video_rtp_loopback PRIVATE
        bsfchat_protocol
        Qt6::Core Qt6::Test LibDataChannel::LibDataChannel)
    # Not on Windows, for the same reason as the other two loopback
    # tests: the runners stall UDP host-candidate binds behind Defender.
    if(NOT WIN32)
        add_test(NAME test_video_rtp_loopback COMMAND test_video_rtp_loopback)
        # Real DTLS handshakes plus four wall-clock delivery windows.
        set_tests_properties(test_video_rtp_loopback PROPERTIES
            TIMEOUT 300 RUN_SERIAL TRUE)
    endif()
endif()

# Receive-side playout buffer (VideoPlayoutBuffer) and its wiring into
# VideoReceivePipeline: steady cadence under keyframe bursts, the ceiling
# as a hard latency bound, zero = the pre-buffer path, loss and long gaps
# without stalls, bounded under clock drift. The buffer cases run on a
# fake clock; the pipeline cases use a stub decoder. The factory still
# links the real backends, hence the same OpenH264 condition.
if(BSFCHAT_ENABLE_VOICE AND BSFCHAT_HAVE_OPENH264)
    qt_add_executable(test_video_playout
        test_video_playout.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/VideoCodecFactory.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/FrameConverter.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/OpenH264Encoder.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/OpenH264Decoder.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/VideoReceivePipeline.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/VideoDecodeHealth.cpp
        ${CMAKE_SOURCE_DIR}/src/core/AppProfile.cpp
    )
    target_include_directories(test_video_playout PRIVATE
        ${CMAKE_SOURCE_DIR}/src ${libyuv_SOURCE_DIR}/include)
    target_compile_definitions(test_video_playout PRIVATE BSFCHAT_HAVE_OPENH264)
    target_link_libraries(test_video_playout PRIVATE
        Qt6::Core Qt6::Gui Qt6::Multimedia Qt6::Test
        yuv openh264::openh264)
    if(APPLE AND NOT IOS)
        target_sources(test_video_playout PRIVATE
            ${CMAKE_SOURCE_DIR}/src/voice/video/MacVTEncoder.mm
            # MacVTEncoder.mm fills its pixel buffers through this.
            ${CMAKE_SOURCE_DIR}/src/voice/video/NV12Pack.cpp
            ${CMAKE_SOURCE_DIR}/src/voice/video/MacVTDecoder.mm
            ${CMAKE_SOURCE_DIR}/src/voice/video/LatencyCriticalActivity.mm)
        target_compile_definitions(test_video_playout PRIVATE BSFCHAT_HAVE_VIDEOTOOLBOX)
        target_link_libraries(test_video_playout PRIVATE
            "-framework VideoToolbox" "-framework CoreMedia" "-framework CoreVideo"
            "-framework Foundation")
    endif()
    add_test(NAME test_video_playout COMMAND test_video_playout)
    set_tests_properties(test_video_playout PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# Receive-cadence probe: measures, over the same real loopback RTP chain,
# how irregularly video reaches the GUI thread and what the playout
# buffer makes of it. A diagnostic, deliberately NOT an add_test — its
# output is numbers for a human, and wall-clock timing on a shared runner
# is exactly what CI cannot promise. Run `probe_video_cadence` (and
# `probe_video_cadence decode`) by hand.
if(BSFCHAT_ENABLE_VOICE AND BSFCHAT_HAVE_OPENH264)
    qt_add_executable(probe_video_cadence
        probe_video_cadence.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/PeerConnectionManager.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/VideoCodecFactory.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/FrameConverter.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/OpenH264Encoder.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/OpenH264Decoder.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/VideoDecodeHealth.cpp
        ${CMAKE_SOURCE_DIR}/src/core/AppProfile.cpp
    )
    target_include_directories(probe_video_cadence PRIVATE
        ${CMAKE_SOURCE_DIR}/src ${libyuv_SOURCE_DIR}/include)
    target_compile_definitions(probe_video_cadence PRIVATE BSFCHAT_HAVE_OPENH264)
    target_link_libraries(probe_video_cadence PRIVATE
        bsfchat_protocol Qt6::Core Qt6::Gui Qt6::Multimedia
        LibDataChannel::LibDataChannel yuv openh264::openh264)
    if(APPLE AND NOT IOS)
        target_sources(probe_video_cadence PRIVATE
            ${CMAKE_SOURCE_DIR}/src/voice/video/MacVTEncoder.mm
            # MacVTEncoder.mm fills its pixel buffers through this.
            ${CMAKE_SOURCE_DIR}/src/voice/video/NV12Pack.cpp
            ${CMAKE_SOURCE_DIR}/src/voice/video/MacVTDecoder.mm)
        target_compile_definitions(probe_video_cadence PRIVATE BSFCHAT_HAVE_VIDEOTOOLBOX)
        target_link_libraries(probe_video_cadence PRIVATE
            "-framework VideoToolbox" "-framework CoreMedia" "-framework CoreVideo")
    endif()
endif()

# Video-player playback maths (qml/js/PlaybackMath.js), driven through a
# QML test runner because that is where the code lives and where the app
# calls it — a C++ copy of the same arithmetic would prove nothing about
# the file VideoPlayerCard.qml actually imports.
#
# Scope is deliberately narrow: time formatting, seek clamping, the
# click-to-seek pixel→ms mapping, and the leave-fullscreen visibility
# rule (tst_playbackmath.qml), plus the Qt input behaviour the control
# bar depends on, checked against a replica of that bar because the real
# component imports the BSFChat module and only the app binary has it
# (tst_transportbarinput.qml — read its header before trusting it).
# Everything else in the player is hit-testing against a live window.
#
# The same runner picks up tests/qml/tst_videostage.qml, which covers the
# voice room's video stage (qml/js/VideoStage.js): grid shape, which feed
# is on the big panel, and where every thumbnail lands. Same reason it
# lives in a .js file — VoiceRoom.qml imports the BSFChat module, which
# only the app binary has.
#
# And tests/qml/tst_channelselection.qml, over qml/js/ChannelSelection.js:
# which channel-sidebar row is highlighted once the voice CONNECTION and
# the displayed VIEW disagree. ChannelList.qml imports the BSFChat module
# too, so the predicate moved out to a .js file to be reachable at all.
find_package(Qt6 QUIET COMPONENTS QuickTest)
if(Qt6QuickTest_FOUND AND NOT ANDROID AND NOT IOS)
    qt_add_executable(test_playback_math qml_test_main.cpp)
    target_compile_definitions(test_playback_math PRIVATE
        QUICK_TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/qml")
    target_link_libraries(test_playback_math PRIVATE
        Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickTest)
    add_test(NAME test_playback_math COMMAND test_playback_math)
    # Headless: this asserts on arithmetic, so it must not need a display
    # (or steal focus from whoever is at the keyboard when ctest runs).
    set_tests_properties(test_playback_math PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# ThemedComboBox label resolution against C++-backed models
# (tests/qml_models/tst_comboboxmodel.qml over qml/js/ComboBoxText.js).
#
# Its own runner rather than another file under tests/qml/, because it
# needs a C++ probe object registered on the engine and the runner above
# is deliberately engine-only. The probe declares its models with the
# same metatypes the app uses — QJsonArray for ServerConnection's
# serverRoles, QVariantList for Settings' audio device lists — which is
# the entire value of the target: the Role-overrides dropdown shipped
# blank because ComboBox's textRole lookup returns "" for every row of a
# QJsonArray, and a test written against a QML array literal (the shape
# the slowmode combo in the same dialog uses) passes on the broken code.
# Same failure mode as comparing the client's permission mask against
# the client's own kAllFlags: green, and blind.
if(Qt6QuickTest_FOUND AND NOT ANDROID AND NOT IOS)
    qt_add_executable(test_combobox_model combobox_model_test_main.cpp)
    target_compile_definitions(test_combobox_model PRIVATE
        QUICK_TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/qml_models")
    target_link_libraries(test_combobox_model PRIVATE
        Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickControls2 Qt6::QuickTest)
    add_test(NAME test_combobox_model COMMAND test_combobox_model)
    # Headless, same reason as above: it asserts on text, not pixels, and
    # must not steal focus from whoever is at the keyboard during ctest.
    set_tests_properties(test_combobox_model PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# REAL shipped components, out of the REAL BSFChat module
# (tests/qml_components/, driven by qml_components_test_main.cpp).
#
# This is the target the bsfchat-lib split was for. Every other QML test in
# this directory is a replica: the module used to be attached to the
# executable, so `import BSFChat` in a test binary failed with "module
# BSFChat is not installed", and the standing substitute for instantiating a
# component was grepping its source text in test_qml_hygiene.cpp. This target
# links bsfchat-lib, which carries the module's qmldir and every QML file in
# its compiled-in resources under :/qt/qml/BSFChat/, so the import resolves
# and the component under test is the file that ships.
#
# Linking the whole client library into a test is the cost, and it is worth
# paying rather than carving out a QML-only library: the module is one module,
# and a second one built from a subset would be a second thing that can drift
# from what the app loads — which is the failure this test exists to end.
# Nothing in the library is CONSTRUCTED here; see the runner's header for the
# two stubs (AppSettings, serverManager) that stand in for the environment
# src/main.cpp builds, and why the real Settings is not one of them.
if(Qt6QuickTest_FOUND AND NOT ANDROID AND NOT IOS)
    qt_add_executable(test_qml_components qml_components_test_main.cpp)
    target_compile_definitions(test_qml_components PRIVATE
        QUICK_TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/qml_components")
    target_link_libraries(test_qml_components PRIVATE
        bsfchat-lib
        Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickControls2 Qt6::QuickTest)
    add_test(NAME test_qml_components COMMAND test_qml_components)
    # Headless, same as the two runners above: it measures layout geometry,
    # not pixels, and must not open a window or steal focus during ctest.
    set_tests_properties(test_qml_components PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# ServerManager's connection-list lifecycle (U-C1). Header-only logic
# (src/net/ServerRoster.h) lifted out of ServerManager precisely so this
# needs no Settings, no ServerConnection, no event loop and no network.
# "Are we already connected to this server?" — the rule that stops a second
# ServerConnection, and with it a second /sync long poll, being built for a
# homeserver the client is already signed into. A real client was found
# running two sync chains on one token because three of the four add paths
# never asked; see tests/test_server_dedup.cpp and src/net/ServerDedup.h.
# Header-only policy: no Settings, no ServerConnection, no event loop.
qt_add_executable(test_server_dedup test_server_dedup.cpp)
target_include_directories(test_server_dedup PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_server_dedup PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_server_dedup COMMAND test_server_dedup)

# One /sync outstanding per connection, ever. Unlike the dedup test above
# this one is about a SINGLE SyncLoop: stop() used to leave the in-flight
# poll running, so a re-authentication inside the 30s window left two
# self-sustaining chains behind. Needs a real MatrixClient and a real event
# loop, because the bug only exists against a server that PARKS the poll —
# so the test brings its own loopback homeserver that does exactly that. No
# outbound network.
qt_add_executable(test_sync_single_flight
    test_sync_single_flight.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MatrixClient.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MediaTicketCache.cpp
    ${CMAKE_SOURCE_DIR}/src/net/AuthError.cpp
    ${CMAKE_SOURCE_DIR}/src/net/SyncLoop.cpp
    ${CMAKE_SOURCE_DIR}/src/net/SyncBackoff.cpp
    ${CMAKE_SOURCE_DIR}/src/util/SearchParser.cpp
)
target_include_directories(test_sync_single_flight PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_sync_single_flight PRIVATE
    bsfchat_protocol
    Qt6::Core Qt6::Network Qt6::Test
)
add_test(NAME test_sync_single_flight COMMAND test_sync_single_flight)

# A live since token refused with 400 M_INVALID_PARAM is dropped for a fresh
# initial sync instead of being retried forever. Loopback server.
qt_add_executable(test_sync_rejected_since
    test_sync_rejected_since.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MatrixClient.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MediaTicketCache.cpp
    ${CMAKE_SOURCE_DIR}/src/net/AuthError.cpp
    ${CMAKE_SOURCE_DIR}/src/net/SyncLoop.cpp
    ${CMAKE_SOURCE_DIR}/src/net/SyncBackoff.cpp
    ${CMAKE_SOURCE_DIR}/src/util/SearchParser.cpp
)
target_include_directories(test_sync_rejected_since PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_sync_rejected_since PRIVATE
    bsfchat_protocol
    Qt6::Core Qt6::Network Qt6::Test
)
add_test(NAME test_sync_rejected_since COMMAND test_sync_rejected_since)

qt_add_executable(test_server_roster test_server_roster.cpp)
target_include_directories(test_server_roster PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_server_roster PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_server_roster COMMAND test_server_roster)

# "Manage Account" after a restart: the per-server identity provider was
# persisted and read by nobody, so a self-hosted deployment's users were
# sent to the hosted portal on every launch after the first. Links the
# real ServerConnection (voice compiled out here, as everywhere outside
# bsfchat-app) because the fallback lives in its accessor; the object
# touches the network only once given credentials, which this never does.
qt_add_executable(test_identity_provider_url
    test_identity_provider_url.cpp
    ${CMAKE_SOURCE_DIR}/src/net/ServerConnection.cpp
    ${CMAKE_SOURCE_DIR}/src/net/ServerConnectionRoomRemoval.cpp
    # ServerConnection gained a BotAdminModel* Q_PROPERTY when feat/bots merged,
    # a SelfRoleModel* with the self-role picker, a ChannelInviteModel* with
    # "add a member to a channel", and a BlockedUsersModel* with blocking.
    # AUTOMOC instantiates each pointer meta-type, which needs the complete
    # type, so every target that compiles ServerConnection.cpp has to carry all
    # four even though these tests use none of them. Expect to add a line here
    # whenever a view-model is hung off ServerConnection — the failure is a
    # static_assert about is_complete<> in qmetatype.h and names the model,
    # which is the only clue it gives.
    ${CMAKE_SOURCE_DIR}/src/model/BotAdminModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/SelfRoleModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/ChannelInviteModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/BlockedUsersModel.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MatrixClient.cpp
    ${CMAKE_SOURCE_DIR}/src/util/TimelineTrace.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MediaTicketCache.cpp
    ${CMAKE_SOURCE_DIR}/src/net/LinkPreviewCache.cpp
    ${CMAKE_SOURCE_DIR}/src/net/SyncLoop.cpp
    ${CMAKE_SOURCE_DIR}/src/net/SyncBackoff.cpp
    ${CMAKE_SOURCE_DIR}/src/net/VoiceSession.cpp
    ${CMAKE_SOURCE_DIR}/src/net/AuthError.cpp
    ${CMAKE_SOURCE_DIR}/src/identity/IdentityClient.cpp
    ${CMAKE_SOURCE_DIR}/src/util/ExternalBrowser.cpp
    ${CMAKE_SOURCE_DIR}/src/core/Settings.cpp
    ${CMAKE_SOURCE_DIR}/src/net/PushRegistrar.cpp
    # Settings keeps access tokens out of the settings file through these.
    ${CMAKE_SOURCE_DIR}/src/core/ServerSecrets.cpp
    ${CMAKE_SOURCE_DIR}/src/core/SecretStore.cpp
    ${CMAKE_SOURCE_DIR}/src/core/AppProfile.cpp
    ${CMAKE_SOURCE_DIR}/src/core/AudioDeviceStatus.cpp
    ${CMAKE_SOURCE_DIR}/src/core/AudioGainSettings.cpp
    # ServerConnection::openMediaExternally downloads with an Authorization
    # header and opens the local copy, so the downloader comes with it.
    ${CMAKE_SOURCE_DIR}/src/core/MediaDownloader.cpp
    ${CMAKE_SOURCE_DIR}/src/model/RoomListModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/MessageModel.cpp
    ${CMAKE_SOURCE_DIR}/src/util/HtmlSanitizer.cpp
    ${CMAKE_SOURCE_DIR}/src/model/ThreadFilterModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/MemberListModel.cpp
    # The mesh-vs-SFU choice is made on every join regardless of whether
    # a transport was compiled in, so it is not voice-gated here either.
    ${CMAKE_SOURCE_DIR}/src/voice/VoiceTransportSelector.cpp
    ${CMAKE_SOURCE_DIR}/src/store/LocalCache.cpp
    ${CMAKE_SOURCE_DIR}/src/util/FileLogger.cpp
    ${CMAKE_SOURCE_DIR}/src/util/MarkdownParser.cpp
    ${CMAKE_SOURCE_DIR}/src/util/MentionRenderer.cpp
    ${CMAKE_SOURCE_DIR}/src/util/PermissionMath.cpp
    ${CMAKE_SOURCE_DIR}/src/util/SearchParser.cpp
)
target_include_directories(test_identity_provider_url PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_identity_provider_url PRIVATE
    bsfchat_protocol
    # Gui is for IdentityClient's QDesktopServices::openUrl and Multimedia
    # for the audio-device names Settings stores; nothing here opens either.
    # The test is QTEST_GUILESS_MAIN — no QGuiApplication, no window system.
    Qt6::Core Qt6::Gui Qt6::Multimedia Qt6::Network Qt6::Sql Qt6::Test
    nlohmann_json::nlohmann_json
)
add_test(NAME test_identity_provider_url COMMAND test_identity_provider_url)

# Whole-document admin writes (server roles, channel overrides, server info,
# screen-share caps): applied locally at once so a second quick edit builds on
# the first, synced copies held back while a write is in flight, the newest
# server copy restored on refusal, latest-wins across rooms. Drives the real
# ServerConnection with hand-emitted MatrixClient replies; same source list as
# test_identity_provider_url above.
qt_add_executable(test_admin_writes
    test_admin_writes.cpp
    ${CMAKE_SOURCE_DIR}/src/net/ServerConnection.cpp
    ${CMAKE_SOURCE_DIR}/src/net/ServerConnectionRoomRemoval.cpp
    # ServerConnection gained a BotAdminModel* Q_PROPERTY when feat/bots merged,
    # a SelfRoleModel* with the self-role picker, a ChannelInviteModel* with
    # "add a member to a channel", and a BlockedUsersModel* with blocking.
    # AUTOMOC instantiates each pointer meta-type, which needs the complete
    # type, so every target that compiles ServerConnection.cpp has to carry all
    # four even though these tests use none of them. Expect to add a line here
    # whenever a view-model is hung off ServerConnection — the failure is a
    # static_assert about is_complete<> in qmetatype.h and names the model,
    # which is the only clue it gives.
    ${CMAKE_SOURCE_DIR}/src/model/BotAdminModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/SelfRoleModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/ChannelInviteModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/BlockedUsersModel.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MatrixClient.cpp
    ${CMAKE_SOURCE_DIR}/src/util/TimelineTrace.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MediaTicketCache.cpp
    ${CMAKE_SOURCE_DIR}/src/net/LinkPreviewCache.cpp
    ${CMAKE_SOURCE_DIR}/src/net/SyncLoop.cpp
    ${CMAKE_SOURCE_DIR}/src/net/SyncBackoff.cpp
    ${CMAKE_SOURCE_DIR}/src/net/VoiceSession.cpp
    ${CMAKE_SOURCE_DIR}/src/net/AuthError.cpp
    ${CMAKE_SOURCE_DIR}/src/identity/IdentityClient.cpp
    ${CMAKE_SOURCE_DIR}/src/util/ExternalBrowser.cpp
    ${CMAKE_SOURCE_DIR}/src/core/Settings.cpp
    ${CMAKE_SOURCE_DIR}/src/net/PushRegistrar.cpp
    # Settings keeps access tokens out of the settings file through these.
    ${CMAKE_SOURCE_DIR}/src/core/ServerSecrets.cpp
    ${CMAKE_SOURCE_DIR}/src/core/SecretStore.cpp
    ${CMAKE_SOURCE_DIR}/src/core/AppProfile.cpp
    ${CMAKE_SOURCE_DIR}/src/core/AudioDeviceStatus.cpp
    ${CMAKE_SOURCE_DIR}/src/core/AudioGainSettings.cpp
    # ServerConnection::openMediaExternally downloads with an Authorization
    # header and opens the local copy, so the downloader comes with it.
    ${CMAKE_SOURCE_DIR}/src/core/MediaDownloader.cpp
    ${CMAKE_SOURCE_DIR}/src/model/RoomListModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/MessageModel.cpp
    ${CMAKE_SOURCE_DIR}/src/util/HtmlSanitizer.cpp
    ${CMAKE_SOURCE_DIR}/src/model/ThreadFilterModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/MemberListModel.cpp
    # The mesh-vs-SFU choice is made on every join regardless of whether
    # a transport was compiled in, so it is not voice-gated here either.
    ${CMAKE_SOURCE_DIR}/src/voice/VoiceTransportSelector.cpp
    ${CMAKE_SOURCE_DIR}/src/store/LocalCache.cpp
    ${CMAKE_SOURCE_DIR}/src/util/FileLogger.cpp
    ${CMAKE_SOURCE_DIR}/src/util/MarkdownParser.cpp
    ${CMAKE_SOURCE_DIR}/src/util/MentionRenderer.cpp
    ${CMAKE_SOURCE_DIR}/src/util/PermissionMath.cpp
    ${CMAKE_SOURCE_DIR}/src/util/SearchParser.cpp
)
target_include_directories(test_admin_writes PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_admin_writes PRIVATE
    bsfchat_protocol
    # Gui is for IdentityClient's QDesktopServices::openUrl and Multimedia
    # for the audio-device names Settings stores; nothing here opens either.
    # The test is QTEST_GUILESS_MAIN — no QGuiApplication, no window system.
    Qt6::Core Qt6::Gui Qt6::Multimedia Qt6::Network Qt6::Sql Qt6::Test
    nlohmann_json::nlohmann_json
)
add_test(NAME test_admin_writes COMMAND test_admin_writes)

# What each user-visible error surface is allowed to say once the homeserver
# has stopped accepting our token (the 2026-09-19 purge). Drives the real
# ServerConnection: no window, no server — MatrixClient's reply signals are
# emitted by hand and the one genuinely asynchronous path talks to a refused
# port on localhost. Same source list as test_identity_provider_url, for the
# same reason (the BotAdminModel* Q_PROPERTY).
qt_add_executable(test_error_surface_guards
    test_error_surface_guards.cpp
    ${CMAKE_SOURCE_DIR}/src/net/ServerConnection.cpp
    ${CMAKE_SOURCE_DIR}/src/net/ServerConnectionRoomRemoval.cpp
    # ServerConnection gained a MediaTicketCache and a MediaDownloader when
    # security/media-tickets merged. This target did not exist on that branch,
    # so it never picked them up — the same cross-branch shape as BotAdminModel.
    ${CMAKE_SOURCE_DIR}/src/net/MediaTicketCache.cpp
    ${CMAKE_SOURCE_DIR}/src/net/LinkPreviewCache.cpp
    ${CMAKE_SOURCE_DIR}/src/core/MediaDownloader.cpp
    ${CMAKE_SOURCE_DIR}/src/model/BotAdminModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/SelfRoleModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/ChannelInviteModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/BlockedUsersModel.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MatrixClient.cpp
    ${CMAKE_SOURCE_DIR}/src/util/TimelineTrace.cpp
    ${CMAKE_SOURCE_DIR}/src/net/SyncLoop.cpp
    ${CMAKE_SOURCE_DIR}/src/net/SyncBackoff.cpp
    ${CMAKE_SOURCE_DIR}/src/net/VoiceSession.cpp
    ${CMAKE_SOURCE_DIR}/src/net/AuthError.cpp
    ${CMAKE_SOURCE_DIR}/src/identity/IdentityClient.cpp
    ${CMAKE_SOURCE_DIR}/src/util/ExternalBrowser.cpp
    ${CMAKE_SOURCE_DIR}/src/core/Settings.cpp
    ${CMAKE_SOURCE_DIR}/src/net/PushRegistrar.cpp
    # Settings keeps access tokens out of the settings file through these.
    ${CMAKE_SOURCE_DIR}/src/core/ServerSecrets.cpp
    ${CMAKE_SOURCE_DIR}/src/core/SecretStore.cpp
    ${CMAKE_SOURCE_DIR}/src/core/AppProfile.cpp
    ${CMAKE_SOURCE_DIR}/src/core/AudioDeviceStatus.cpp
    ${CMAKE_SOURCE_DIR}/src/core/AudioGainSettings.cpp
    ${CMAKE_SOURCE_DIR}/src/model/RoomListModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/MessageModel.cpp
    ${CMAKE_SOURCE_DIR}/src/util/HtmlSanitizer.cpp
    ${CMAKE_SOURCE_DIR}/src/model/ThreadFilterModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/MemberListModel.cpp
    ${CMAKE_SOURCE_DIR}/src/voice/VoiceTransportSelector.cpp
    ${CMAKE_SOURCE_DIR}/src/store/LocalCache.cpp
    ${CMAKE_SOURCE_DIR}/src/util/FileLogger.cpp
    ${CMAKE_SOURCE_DIR}/src/util/MarkdownParser.cpp
    ${CMAKE_SOURCE_DIR}/src/util/MentionRenderer.cpp
    ${CMAKE_SOURCE_DIR}/src/util/PermissionMath.cpp
    ${CMAKE_SOURCE_DIR}/src/util/SearchParser.cpp
)
target_include_directories(test_error_surface_guards PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_error_surface_guards PRIVATE
    bsfchat_protocol
    Qt6::Core Qt6::Gui Qt6::Multimedia Qt6::Network Qt6::Sql Qt6::Test
    nlohmann_json::nlohmann_json
)
add_test(NAME test_error_surface_guards COMMAND test_error_surface_guards)

# WHEN the upload failure signals fire and WHOSE upload they describe, rather
# than what they say. Same sources as test_error_surface_guards above — it is
# the same ServerConnection and the same counter — kept as its own target
# because it pins the two invariants that file does not: a pre-flight failure
# must not be reported before sendMediaMessage has returned to the caller that
# is about to count the upload, and an upload the composer did not start must
# never arrive on mediaSendFailed / mediaSendCompleted at all. Read the header
# of the .cpp for the two composer defects they prevent.
qt_add_executable(test_composer_upload_lock
    test_composer_upload_lock.cpp
    ${CMAKE_SOURCE_DIR}/src/net/ServerConnection.cpp
    ${CMAKE_SOURCE_DIR}/src/net/ServerConnectionRoomRemoval.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MediaTicketCache.cpp
    ${CMAKE_SOURCE_DIR}/src/net/LinkPreviewCache.cpp
    ${CMAKE_SOURCE_DIR}/src/core/MediaDownloader.cpp
    ${CMAKE_SOURCE_DIR}/src/model/BotAdminModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/SelfRoleModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/ChannelInviteModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/BlockedUsersModel.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MatrixClient.cpp
    ${CMAKE_SOURCE_DIR}/src/util/TimelineTrace.cpp
    ${CMAKE_SOURCE_DIR}/src/net/SyncLoop.cpp
    ${CMAKE_SOURCE_DIR}/src/net/SyncBackoff.cpp
    ${CMAKE_SOURCE_DIR}/src/net/VoiceSession.cpp
    ${CMAKE_SOURCE_DIR}/src/net/AuthError.cpp
    ${CMAKE_SOURCE_DIR}/src/identity/IdentityClient.cpp
    ${CMAKE_SOURCE_DIR}/src/util/ExternalBrowser.cpp
    ${CMAKE_SOURCE_DIR}/src/core/Settings.cpp
    ${CMAKE_SOURCE_DIR}/src/net/PushRegistrar.cpp
    # Settings keeps access tokens out of the settings file through these.
    ${CMAKE_SOURCE_DIR}/src/core/ServerSecrets.cpp
    ${CMAKE_SOURCE_DIR}/src/core/SecretStore.cpp
    ${CMAKE_SOURCE_DIR}/src/core/AppProfile.cpp
    ${CMAKE_SOURCE_DIR}/src/core/AudioDeviceStatus.cpp
    ${CMAKE_SOURCE_DIR}/src/core/AudioGainSettings.cpp
    ${CMAKE_SOURCE_DIR}/src/model/RoomListModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/MessageModel.cpp
    ${CMAKE_SOURCE_DIR}/src/util/HtmlSanitizer.cpp
    ${CMAKE_SOURCE_DIR}/src/model/ThreadFilterModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/MemberListModel.cpp
    ${CMAKE_SOURCE_DIR}/src/voice/VoiceTransportSelector.cpp
    ${CMAKE_SOURCE_DIR}/src/store/LocalCache.cpp
    ${CMAKE_SOURCE_DIR}/src/util/FileLogger.cpp
    ${CMAKE_SOURCE_DIR}/src/util/MarkdownParser.cpp
    ${CMAKE_SOURCE_DIR}/src/util/MentionRenderer.cpp
    ${CMAKE_SOURCE_DIR}/src/util/PermissionMath.cpp
    ${CMAKE_SOURCE_DIR}/src/util/SearchParser.cpp
)
target_include_directories(test_composer_upload_lock PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_composer_upload_lock PRIVATE
    bsfchat_protocol
    Qt6::Core Qt6::Gui Qt6::Multimedia Qt6::Network Qt6::Sql Qt6::Test
    nlohmann_json::nlohmann_json
)
add_test(NAME test_composer_upload_lock COMMAND test_composer_upload_lock)

# Publish gate for the QML snapshot lists (DMs, server members, bans): a
# changed list must announce itself, an identical rebuild must stay silent
# (U-H2). Header-only (src/net/SnapshotGate.h), so no ServerConnection needed.
qt_add_executable(test_snapshot_gate test_snapshot_gate.cpp)
target_include_directories(test_snapshot_gate PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_snapshot_gate PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_snapshot_gate COMMAND test_snapshot_gate)

# Channel-list unread dot: first-sight seeding of the read marker, and the
# server-clock rule for everything written to it. Header-only
# (src/core/ReadState.h), so no Settings and no QSettings file.
qt_add_executable(test_read_state test_read_state.cpp)
target_include_directories(test_read_state PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_read_state PRIVATE
    BSFCHAT_QML_DIR="${CMAKE_SOURCE_DIR}/qml"
    # The read marker has a C++ half as well as a QML one, and the half a
    # phone depends on lives in main.cpp's application-state handler. Scanned
    # rather than linked: pulling ServerConnection in here would drag the
    # whole app — multimedia, identity, voice — into a test about two
    # integers.
    BSFCHAT_SRC_DIR="${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_read_state PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_read_state COMMAND test_read_state)

# Typing indicators expire on the client too: servers before the empty-list
# fix never told anyone a user had stopped. Header-only (src/util/TypingExpiry.h).
qt_add_executable(test_typing_expiry test_typing_expiry.cpp)
target_include_directories(test_typing_expiry PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_typing_expiry PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_typing_expiry COMMAND test_typing_expiry)

# Add-server URL resolution: normalisation, Matrix .well-known discovery,
# and the honest login-flow outcome that replaced "any error means
# password-only" (which is how `bsfchat.com` produced a registration form
# for a web server). ServerDiscovery takes its HTTP as a std::function, so
# this needs no network, no event loop and no Settings.
# Ownership of the bsfchat:// forwarding socket. The old install() unlinked
# a live instance's socket, so deep links silently went to the newest process.
qt_add_executable(test_url_handler
    test_url_handler.cpp
    ${CMAKE_SOURCE_DIR}/src/core/UrlHandler.cpp
    ${CMAKE_SOURCE_DIR}/src/core/AppProfile.cpp
)
target_include_directories(test_url_handler PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_url_handler PRIVATE Qt6::Core Qt6::Gui Qt6::Network Qt6::Test)
add_test(NAME test_url_handler COMMAND test_url_handler)

# Correlating an async reply with its request. Qt::SingleShotConnection does
# NOT mean "only one slot runs" — that misreading crossed uploads and DMs over.
# Server-side link previews (audit Q-S4): the per-URL cache, request
# de-duplication, concurrency cap, negative TTLs and the "this server has no
# preview_url" verdict in front of MatrixClient::previewUrl. No network: the
# test plays the server by calling fetchSucceeded/fetchFailed directly.
qt_add_executable(test_link_preview_cache
    test_link_preview_cache.cpp
    ${CMAKE_SOURCE_DIR}/src/net/LinkPreviewCache.cpp
)
target_include_directories(test_link_preview_cache PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_link_preview_cache PRIVATE Qt6::Core Qt6::Test bsfchat_protocol)
add_test(NAME test_link_preview_cache COMMAND test_link_preview_cache)

qt_add_executable(test_tokened_reply test_tokened_reply.cpp)
target_include_directories(test_tokened_reply PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_tokened_reply PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_tokened_reply COMMAND test_tokened_reply)

# One DM room per peer: the existing-room lookup, the in-flight create guard,
# the m.direct merge that lets the INVITED side recognise a DM at all, and —
# the other half of the same question — that a room recognised as a DM by
# EITHER side is kept out of every one of this server's channel lists.
# DirectRooms.h is header-only; RoomListModel is where the exclusion lives and
# pulls in nothing but Qt Core (ChannelRestore.h and VoiceRoster.h are headers
# too), so this still needs neither the protocol lib nor a network.
qt_add_executable(test_direct_rooms
    test_direct_rooms.cpp
    ${CMAKE_SOURCE_DIR}/src/model/RoomListModel.cpp
)
target_include_directories(test_direct_rooms PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_direct_rooms PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_direct_rooms COMMAND test_direct_rooms)

# "This room is gone for me" (audit R-1): the rooms.leave parser and the
# join-vs-leave rule, the /joined_rooms reconcile decision, and
# LocalCache::forgetRoom. RoomRemoval.h is header-only; LocalCache needs Sql.
qt_add_executable(test_room_removal
    test_room_removal.cpp
    ${CMAKE_SOURCE_DIR}/src/store/LocalCache.cpp
)
target_include_directories(test_room_removal PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_room_removal PRIVATE
    bsfchat_protocol
    Qt6::Core Qt6::Sql Qt6::Test
)
add_test(NAME test_room_removal COMMAND test_room_removal)

# English plural forms for "%n thing(s)" strings (audit 3). Header-only.
qt_add_executable(test_english_plurals test_english_plurals.cpp)
target_include_directories(test_english_plurals PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_english_plurals PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_english_plurals COMMAND test_english_plurals)

# Notify-level default shared with the server's push rules (audit 3).
qt_add_executable(test_notify_level test_notify_level.cpp)
target_include_directories(test_notify_level PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_notify_level PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_notify_level COMMAND test_notify_level)

# Pending invites as the sidebar shows them (audit 3, #6): what is read out
# of rooms.invite's stripped state. Header-only.
qt_add_executable(test_pending_invites test_pending_invites.cpp)
target_include_directories(test_pending_invites PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_pending_invites PRIVATE bsfchat_protocol Qt6::Core Qt6::Test)
add_test(NAME test_pending_invites COMMAND test_pending_invites)

# Media cache identity. The key used to include the access token, so every
# re-login re-downloaded every image the user had ever seen.
qt_add_executable(test_media_cache_key
    test_media_cache_key.cpp
    ${CMAKE_SOURCE_DIR}/src/core/MediaDownloader.cpp
    ${CMAKE_SOURCE_DIR}/src/util/ExternalBrowser.cpp
)
target_include_directories(test_media_cache_key PRIVATE ${CMAKE_SOURCE_DIR}/src)
# Qt6::Gui for QDesktopServices: the downloader gained openDownloaded(), which
# hands a LOCAL file to the desktop so that "open this attachment" never puts a
# media URL in front of the system browser.
target_link_libraries(test_media_cache_key PRIVATE Qt6::Core Qt6::Gui Qt6::Network Qt6::Test)
add_test(NAME test_media_cache_key COMMAND test_media_cache_key)
# This target links Qt6::Gui, so QTEST_MAIN expands to QGuiApplication, which
# initialises a platform plugin before a single case runs. On a headless Linux
# runner that aborts: "could not connect to display". Most tests here link only
# Qt6::Core and get a QCoreApplication, which is why they need nothing.
#
# macOS hides the difference — Cocoa initialises without a display — so this
# passed locally and on the macOS job and failed only on Linux. If you add a
# QTEST_MAIN test that links Qt6::Gui or Qt6::Widgets, it needs this line too.
#
# The other way out is QTEST_GUILESS_MAIN, which test_url_handler uses for the
# same reason — it links Qt6::Gui but needs no display, so it just declines the
# GUI app. That is the better fix where the test genuinely does not touch Gui;
# offscreen is used here because it is correct either way and this change is
# unblocking a release.
set_tests_properties(test_media_cache_key PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# Deleting a message must be able to fail. redactEvent reported nothing at
# all, so a refused delete looked exactly like an accepted one.
qt_add_executable(test_redaction_result
    test_redaction_result.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MatrixClient.cpp
    ${CMAKE_SOURCE_DIR}/src/util/TimelineTrace.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MediaTicketCache.cpp
    ${CMAKE_SOURCE_DIR}/src/net/AuthError.cpp
    ${CMAKE_SOURCE_DIR}/src/util/SearchParser.cpp
)
target_include_directories(test_redaction_result PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_redaction_result
    PRIVATE Qt6::Core Qt6::Network Qt6::Test bsfchat_protocol nlohmann_json::nlohmann_json)
add_test(NAME test_redaction_result COMMAND test_redaction_result)

# Central 401 detection: one dead-token reply from ANY authenticated endpoint
# has to end the session, and the watcher that spots it must not eat the body
# its call site is about to read. Drives the real MatrixClient against a stub
# homeserver because the ordering hazard only exists against a real reply.
qt_add_executable(test_token_rejection
    test_token_rejection.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MatrixClient.cpp
    ${CMAKE_SOURCE_DIR}/src/util/TimelineTrace.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MediaTicketCache.cpp
    ${CMAKE_SOURCE_DIR}/src/net/AuthError.cpp
    ${CMAKE_SOURCE_DIR}/src/util/SearchParser.cpp
)
target_include_directories(test_token_rejection PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_token_rejection
    PRIVATE Qt6::Core Qt6::Network Qt6::Test bsfchat_protocol nlohmann_json::nlohmann_json)
add_test(NAME test_token_rejection COMMAND test_token_rejection)

# Channel reorder keeps the channel in its category (audit 3, #7): the
# request setChannelOrder sends, against a capturing stub server.
qt_add_executable(test_channel_order
    test_channel_order.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MatrixClient.cpp
    ${CMAKE_SOURCE_DIR}/src/util/TimelineTrace.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MediaTicketCache.cpp
    ${CMAKE_SOURCE_DIR}/src/net/AuthError.cpp
    ${CMAKE_SOURCE_DIR}/src/util/SearchParser.cpp
)
target_include_directories(test_channel_order PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_channel_order
    PRIVATE Qt6::Core Qt6::Network Qt6::Test bsfchat_protocol nlohmann_json::nlohmann_json)
add_test(NAME test_channel_order COMMAND test_channel_order)

# 401 classification: the client had no dead-token handling at all, so an
# expired access token showed as a permanent "Reconnecting…".
# Which server a BSFChat ID sign-in is for (identity audit 2026-09, C1): the
# RFC 8707 resource derived from the homeserver, the nonce, and the check
# that refuses to post an id_token audienced to anybody else. Header-only
# (src/identity/OidcRequest.h) — no browser, no socket, no GUI.
qt_add_executable(test_oidc_request test_oidc_request.cpp)
target_include_directories(test_oidc_request PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_oidc_request PRIVATE bsfchat_protocol Qt6::Core Qt6::Test)
add_test(NAME test_oidc_request COMMAND test_oidc_request)

# Joining voice must not freeze the window while the audio devices open:
# AudioEngine::startAsync() returns at once and reports later, exactly once,
# and never lets a stale verdict through after a stop. Real AudioEngine and
# AudioWorker from bsfchat-lib; works with or without audio devices.
if(BSFCHAT_ENABLE_VOICE)
    qt_add_executable(test_audio_engine_async test_audio_engine_async.cpp)
    target_include_directories(test_audio_engine_async PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(test_audio_engine_async PRIVATE bsfchat-lib Qt6::Test)
    add_test(NAME test_audio_engine_async COMMAND test_audio_engine_async)
    set_tests_properties(test_audio_engine_async PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# Quitting must not crash: App has to destroy PushManager, NotificationManager
# and ServerManager (with its ServerConnections) before the Settings they all
# point at. The real App from bsfchat-lib with one restored sign-in; scratch
# settings, in-memory secret store, a server address nothing listens on. The
# order is asserted directly, and the asan+ubsan job sees the use-after-free
# itself.
if(NOT ANDROID AND NOT IOS)
    qt_add_executable(test_app_teardown test_app_teardown.cpp)
    target_include_directories(test_app_teardown PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(test_app_teardown PRIVATE bsfchat-lib Qt6::Test)
    add_test(NAME test_app_teardown COMMAND test_app_teardown)
    set_tests_properties(test_app_teardown PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# Auth first: the app's BSFChat ID session. Single-use refresh tokens must be
# requested one at a time and saved before use, or two joins at once sign the
# user out everywhere. Fake transport and an in-memory secret store: no
# network, no OS keychain.
qt_add_executable(test_identity_session
    test_identity_session.cpp
    ${CMAKE_SOURCE_DIR}/src/identity/IdentitySession.cpp
    ${CMAKE_SOURCE_DIR}/src/core/SecretStore.cpp
    ${CMAKE_SOURCE_DIR}/src/core/AppProfile.cpp
)
target_include_directories(test_identity_session PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_identity_session PRIVATE bsfchat_protocol Qt6::Core Qt6::Network Qt6::Test)
if(BSFCHAT_ENABLE_KEYCHAIN)
    target_link_libraries(test_identity_session PRIVATE qt6keychain)
    target_compile_definitions(test_identity_session PRIVATE BSFCHAT_HAVE_KEYCHAIN)
endif()
add_test(NAME test_identity_session COMMAND test_identity_session)

# Chat-server access tokens out of the plaintext settings file (audit C-5/C-4):
# the one-time migration, the per-account keys, and no-secure-store behaviour.
# Scratch INI file and an in-memory secret store: no OS keychain touched.
qt_add_executable(test_server_secrets
    test_server_secrets.cpp
    ${CMAKE_SOURCE_DIR}/src/core/ServerSecrets.cpp
    ${CMAKE_SOURCE_DIR}/src/core/SecretStore.cpp
    ${CMAKE_SOURCE_DIR}/src/core/AppProfile.cpp
)
target_include_directories(test_server_secrets PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_server_secrets PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_server_secrets COMMAND test_server_secrets)

# The real OS credential store via QtKeychain. Skips where none is reachable.
if(BSFCHAT_ENABLE_KEYCHAIN)
    qt_add_executable(test_secret_store
        test_secret_store.cpp
        ${CMAKE_SOURCE_DIR}/src/core/SecretStore.cpp
        ${CMAKE_SOURCE_DIR}/src/core/AppProfile.cpp
    )
    target_include_directories(test_secret_store PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(test_secret_store PRIVATE Qt6::Core Qt6::Test qt6keychain)
    target_compile_definitions(test_secret_store PRIVATE BSFCHAT_HAVE_KEYCHAIN)
    add_test(NAME test_secret_store COMMAND test_secret_store)
endif()

# One browser, one sign-in at a time (the 2026-09-24 mobile 403). Compiles the
# real IdentityClient and drives its process-wide serialisation through a test
# presenter, so no system browser is launched by the suite. Gui is for
# QDesktopServices, which the presenter stands in for and nothing here calls.
qt_add_executable(test_oidc_serialisation
    test_oidc_serialisation.cpp
    ${CMAKE_SOURCE_DIR}/src/identity/IdentityClient.cpp
    ${CMAKE_SOURCE_DIR}/src/util/ExternalBrowser.cpp
)
target_include_directories(test_oidc_serialisation PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_oidc_serialisation PRIVATE
    bsfchat_protocol Qt6::Core Qt6::Gui Qt6::Network Qt6::Test)
add_test(NAME test_oidc_serialisation COMMAND test_oidc_serialisation)

# "Sign-in must never fail silently" — the Linux release-tarball report of
# 2026-09-24, where clicking Sign in did nothing at all. Pure argv shaping,
# the IdentityClient surface, and how a browser that will not open interacts
# with the serialisation above. Runs anywhere.
qt_add_executable(test_external_browser
    test_external_browser.cpp
    ${CMAKE_SOURCE_DIR}/src/identity/IdentityClient.cpp
    ${CMAKE_SOURCE_DIR}/src/util/ExternalBrowser.cpp
)
target_include_directories(test_external_browser PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_external_browser PRIVATE
    bsfchat_protocol
    Qt6::Core Qt6::Gui Qt6::Network Qt6::Test
)
add_test(NAME test_external_browser COMMAND test_external_browser)

qt_add_executable(test_auth_error
    test_auth_error.cpp
    ${CMAKE_SOURCE_DIR}/src/net/AuthError.cpp
)
target_include_directories(test_auth_error PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_auth_error PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_auth_error COMMAND test_auth_error)

# Recovery from a server-side token purge (the 2026-09-19 incident): what a
# "reconnect" is allowed to do once the homeserver has rejected our token,
# and the reversibility that keeps the expired-session surface from latching.
# Header-only (src/net/SessionAuth.h) — no connection, no event loop, no
# network, and deliberately no GUI.
qt_add_executable(test_session_auth test_session_auth.cpp)
target_include_directories(test_session_auth PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_session_auth PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_session_auth COMMAND test_session_auth)

qt_add_executable(test_server_discovery
    test_server_discovery.cpp
    ${CMAKE_SOURCE_DIR}/src/net/ServerDiscovery.cpp
)
target_include_directories(test_server_discovery PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_server_discovery PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_server_discovery COMMAND test_server_discovery)

# Video surface fan-out (VideoStreamRegistry): one decoded stream feeding
# several QML sinks at once. That is what lets a popped-out feed keep its
# in-room tile live, and what makes a fullscreen window a third surface
# rather than a theft. Needs Qt Multimedia for QVideoSink/QVideoFrame but
# no decoder, no capture device, no network and no window.
qt_add_executable(test_video_registry
    test_video_registry.cpp
    ${CMAKE_SOURCE_DIR}/src/voice/video/VideoStreamRegistry.cpp
)
target_include_directories(test_video_registry PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_video_registry PRIVATE
    Qt6::Core Qt6::Gui Qt6::Multimedia Qt6::Test)
add_test(NAME test_video_registry COMMAND test_video_registry)
# QTEST_MAIN builds a QApplication for the multimedia types; offscreen so
# it never opens a window or steals focus from whoever is at the keyboard.
set_tests_properties(test_video_registry PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# The mobile keyboard bridge's cursor watch. Links src/core/MobileKeyboard.cpp
# directly rather than bsfchat-lib: the class depends on nothing but Qt Gui,
# and the whole point of the file is that it can be reasoned about on its own.
# Offscreen; the iOS half (MobileKeyboardIos.mm) is not built here at all, so
# iosPlatformScrollOffset() is the inline stub. One case does construct a
# QWindow, because the baseline the bridge shrinks from is a window rectangle
# and the bug worth a test was it being taken from the screen instead.
qt_add_executable(test_mobile_keyboard
    test_mobile_keyboard.cpp
    ${CMAKE_SOURCE_DIR}/src/core/MobileKeyboard.cpp
)
target_include_directories(test_mobile_keyboard PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_mobile_keyboard PRIVATE Qt6::Gui Qt6::Test)
add_test(NAME test_mobile_keyboard COMMAND test_mobile_keyboard)
# Headless like every other GUI-linked test here: it must not open a window
# or steal focus from whoever is at the keyboard during ctest.
set_tests_properties(test_mobile_keyboard PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# Source-text guards for QML hazards no test binary can reach (the BSFChat
# QML module lives inside the app). See the file header for the rc.6 story.
qt_add_executable(test_qml_hygiene test_qml_hygiene.cpp)
target_compile_definitions(test_qml_hygiene PRIVATE
    BSFCHAT_QML_DIR="${CMAKE_SOURCE_DIR}/qml"
    BSFCHAT_SRC_DIR="${CMAKE_SOURCE_DIR}/src"
    # The orientation guard reads ios/Info.plist.in and
    # android/AndroidManifest.xml, which are neither QML nor src.
    BSFCHAT_ROOT_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_qml_hygiene PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_qml_hygiene COMMAND test_qml_hygiene)

# Bot accounts: the badge cache and its fetch policy, the MANAGE_BOTS bit, the
# two models' badge roles, the management pane's view-model, and source-text
# guards that a bot's one-time access token never reaches a log file or
# persisted state.
#
# No network, no event loop, no GUI — BotAdminModel reaches the server through
# std::function hooks (the seam VoiceSession uses for its transport) so the
# whole dialog can be driven headlessly. The last three cases scan the sources
# instead of exercising them, in the spirit of test_qml_hygiene: a printed
# credential is not something a running test can observe.
qt_add_executable(test_bots
    test_bots.cpp
    ${CMAKE_SOURCE_DIR}/src/model/BotAdminModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/MemberListModel.cpp
    ${CMAKE_SOURCE_DIR}/src/model/MessageModel.cpp
    ${CMAKE_SOURCE_DIR}/src/util/HtmlSanitizer.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MediaTicketCache.cpp
    ${CMAKE_SOURCE_DIR}/src/model/ThreadFilterModel.cpp
    ${CMAKE_SOURCE_DIR}/src/util/MarkdownParser.cpp
    ${CMAKE_SOURCE_DIR}/src/util/MentionRenderer.cpp
    ${CMAKE_SOURCE_DIR}/src/util/PermissionMath.cpp
    ${CMAKE_SOURCE_DIR}/src/util/SearchParser.cpp
)
target_include_directories(test_bots PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_bots PRIVATE
    BSFCHAT_QML_DIR="${CMAKE_SOURCE_DIR}/qml"
    BSFCHAT_SRC_DIR="${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_bots PRIVATE
    bsfchat_protocol
    Qt6::Core Qt6::Test
)
add_test(NAME test_bots COMMAND test_bots)

# Line breaks in a plain body that gets promoted to HTML — the "(edited)"
# badge, the m.emote prefix, the mention renderer. QTextDocument is the
# importer behind TextEdit.RichText, so laying the markup out and counting
# lines is what the user sees; Qt6::Gui is here for that and nothing else, and
# offscreen keeps it off a display (and off macOS's permission dialogs).
qt_add_executable(test_message_render
    test_message_render.cpp
    ${CMAKE_SOURCE_DIR}/src/model/MessageModel.cpp
    ${CMAKE_SOURCE_DIR}/src/util/HtmlSanitizer.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MediaTicketCache.cpp
    ${CMAKE_SOURCE_DIR}/src/model/ThreadFilterModel.cpp
    ${CMAKE_SOURCE_DIR}/src/util/MarkdownParser.cpp
    ${CMAKE_SOURCE_DIR}/src/util/MentionRenderer.cpp
)
target_include_directories(test_message_render PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_message_render PRIVATE
    BSFCHAT_QML_DIR="${CMAKE_SOURCE_DIR}/qml")
target_link_libraries(test_message_render PRIVATE
    bsfchat_protocol
    Qt6::Core Qt6::Gui Qt6::Test
)
add_test(NAME test_message_render COMMAND test_message_render)
set_tests_properties(test_message_render PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# The member-facing self-assignable role picker: SelfRoleModel driven through
# its std::function hooks (no network, no event loop, no GUI — the seam
# BotAdminModel and VoiceSession use), plus source-text scans that the picker
# is reachable without a permission and does not re-implement the model's
# filtering in QML where nothing headless can see it.
qt_add_executable(test_self_roles
    test_self_roles.cpp
    ${CMAKE_SOURCE_DIR}/src/model/SelfRoleModel.cpp
)
target_include_directories(test_self_roles PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_self_roles PRIVATE
    BSFCHAT_QML_DIR="${CMAKE_SOURCE_DIR}/qml"
    BSFCHAT_SRC_DIR="${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_self_roles PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_self_roles COMMAND test_self_roles)

# Adding a member — person or bot — to a channel: POST /rooms/{id}/invite,
# which the server has always had and the client never called.
#
# ChannelInviteModel driven through its std::function hooks (no network, no
# event loop, no GUI — the seam BotAdminModel and VoiceSession use), plus
# source scans for what a headless test cannot reach: that the affordance
# exists, that its gate is the flag PROTOCOL defines rather than a number
# typed into a QML binding, and that the gate mutes the control instead of
# deleting it. bsfchat_protocol is linked for that first anchor, which is the
# whole point — see the header of test_channel_invite.cpp.
qt_add_executable(test_channel_invite
    test_channel_invite.cpp
    ${CMAKE_SOURCE_DIR}/src/model/ChannelInviteModel.cpp
    ${CMAKE_SOURCE_DIR}/src/util/PermissionMath.cpp
)
target_include_directories(test_channel_invite PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_channel_invite PRIVATE
    BSFCHAT_QML_DIR="${CMAKE_SOURCE_DIR}/qml"
    BSFCHAT_SRC_DIR="${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_channel_invite PRIVATE
    bsfchat_protocol
    Qt6::Core Qt6::Test
)
add_test(NAME test_channel_invite COMMAND test_channel_invite)

# macOS screen capture path selection + failure handling, and a source guard
# on MacScreenCapturer.mm. Pure logic (voice/ScreenCapturePolicy.h is
# header-only) plus a read of the .mm, so it builds and runs on every
# platform and never touches ScreenCaptureKit — running a real capture on a
# dev Mac pops the Screen Recording prompts this exists to prevent.
qt_add_executable(test_screen_capture_policy test_screen_capture_policy.cpp)
target_include_directories(test_screen_capture_policy PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_screen_capture_policy PRIVATE
    BSFCHAT_SRC_DIR="${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_screen_capture_policy PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_screen_capture_policy COMMAND test_screen_capture_policy)

# Blocking, reporting and account deletion — the App Store gates (Apple
# guideline 1.2 for user-generated content, 5.1.1(v) for account deletion).
#
# Every one of these fails SILENTLY when it is wrong, which is why they are
# pinned here rather than left to a live server: a block list written from a
# stale copy unblocks everybody, a report to a mistyped path answers 404 under
# a dialog that says "sent", a 429 surfaced without its wait makes the user
# press the button again, and a UIA 401 mistaken for a dead token replaces the
# password prompt with a sign-in banner.
#
# All four are header-only (net/IgnoredUsers.h, net/ReportRequest.h,
# net/MatrixFailure.h, net/DeactivateFlow.h) precisely so this needs no socket
# and no event loop; BlockedUsersModel comes in as a source and is driven
# through its std::function hooks, the seam SelfRoleModel uses.
#
# bsfchat_protocol is linked for UserId::is_valid — the client mirrors the
# server's ignore-list validation by calling the SAME function, so the two
# cannot drift into disagreeing about what a user id is.
#
# The source scans at the end cover what nothing headless can reach: that the
# controls exist on all three entry points, that the member list has a
# long-press so they are reachable on a phone at all, that both shells can
# open every new dialog (U-C2), and that the report dialog does not promise an
# outcome the server does not deliver.
qt_add_executable(test_ugc_safety
    test_ugc_safety.cpp
    ${CMAKE_SOURCE_DIR}/src/model/BlockedUsersModel.cpp
)
target_include_directories(test_ugc_safety PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_ugc_safety PRIVATE
    BSFCHAT_QML_DIR="${CMAKE_SOURCE_DIR}/qml"
    BSFCHAT_SRC_DIR="${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_ugc_safety PRIVATE
    bsfchat_protocol
    Qt6::Core Qt6::Test
)
add_test(NAME test_ugc_safety COMMAND test_ugc_safety)

# The iOS camera-video port, minus the hardware.
#
# Covers the orientation rule and its effect on FrameConverter, the
# I420 -> NV12 packing the VideoToolbox encoder feeds its pixel buffers
# with, the lazy camera-permission rule, and what this build actually
# advertises and negotiates for video. Nothing here opens a camera, a
# microphone, a screen or an encode session — it must stay that way, so
# that it runs on the owner's Mac without a TCC prompt.
#
# Conditioned on voice ONLY (not on BSFCHAT_HAVE_OPENH264, unlike its
# neighbours): the whole point of the advertising cases is to run on a
# build that has no software H.264 — which is precisely the iOS shape —
# and skipping them wherever openh264 is missing would skip them exactly
# where they matter.
if(BSFCHAT_ENABLE_VOICE)
    qt_add_executable(test_mobile_video
        test_mobile_video.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/VideoCodecFactory.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/FrameConverter.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/NV12Pack.cpp
        # The platform-free halves of the Android MediaCodec backend:
        # buffer geometry and Annex-B inspection. Unconditional, exactly
        # like NV12Pack.cpp above — they touch no NDK header, and a Mac
        # or a Linux runner is the ONLY place they get executed at all,
        # since the Android job builds no tests and there is no device in
        # CI. Guarding them behind if(ANDROID) would mean shipping the
        # riskiest arithmetic in the port with zero coverage.
        ${CMAKE_SOURCE_DIR}/src/voice/video/MediaCodecLayout.cpp
        ${CMAKE_SOURCE_DIR}/src/voice/video/MediaCodecAnnexB.cpp
    )
    # PeerCaps.h parses the caps JSON, so the negotiation cases need the
    # same header-only json the app builds against.
    target_include_directories(test_mobile_video PRIVATE
        ${CMAKE_SOURCE_DIR}/src ${libyuv_SOURCE_DIR}/include
        ${nlohmann_json_SOURCE_DIR}/include)
    target_link_libraries(test_mobile_video PRIVATE
        Qt6::Core Qt6::Gui Qt6::Multimedia Qt6::Test yuv)
    if(BSFCHAT_HAVE_OPENH264)
        target_sources(test_mobile_video PRIVATE
            ${CMAKE_SOURCE_DIR}/src/voice/video/OpenH264Encoder.cpp
            ${CMAKE_SOURCE_DIR}/src/voice/video/OpenH264Decoder.cpp)
        target_compile_definitions(test_mobile_video PRIVATE
            BSFCHAT_HAVE_OPENH264)
        target_link_libraries(test_mobile_video PRIVATE openh264::openh264)
    endif()
    # The platform hardware backend, as an if/elseif chain MIRRORING the
    # one in the top-level CMakeLists.txt. It has to be the same shape,
    # because the advertising cases below assert what that chain produces
    # — and when this target was missing the WIN32 arm it compiled with
    # NO backend at all on Windows (openh264 is excluded there, APPLE is
    # false), so h264EncodeProfiles() came back empty and two cases
    # failed on one platform only. test_mobile_video.cpp now refuses to
    # compile in that state rather than failing at run time; see the
    # #error at the top of it.
    #
    # `APPLE`, not `APPLE AND NOT IOS`: the iOS build takes this branch
    # too, and the advertising cases exist to check exactly that.
    if(APPLE)
        target_sources(test_mobile_video PRIVATE
            ${CMAKE_SOURCE_DIR}/src/voice/video/MacVTEncoder.mm
            ${CMAKE_SOURCE_DIR}/src/voice/video/MacVTDecoder.mm)
        # NV12Pack.cpp is already in this target's main source list —
        # the packing cases need it on every platform, not just Apple.
        target_compile_definitions(test_mobile_video PRIVATE
            BSFCHAT_HAVE_VIDEOTOOLBOX)
        target_link_libraries(test_mobile_video PRIVATE
            "-framework VideoToolbox" "-framework CoreMedia"
            "-framework CoreVideo" "-framework Foundation")
    elseif(WIN32)
        target_sources(test_mobile_video PRIVATE
            ${CMAKE_SOURCE_DIR}/src/voice/video/MFEncoder.cpp
            ${CMAKE_SOURCE_DIR}/src/voice/video/MFDecoder.cpp)
        target_compile_definitions(test_mobile_video PRIVATE
            BSFCHAT_HAVE_MEDIAFOUNDATION)
        target_link_libraries(test_mobile_video PRIVATE
            mfplat mfuuid mf mfreadwrite wmcodecdspuuid ole32 oleaut32)
    elseif(ANDROID)
        # Mirrors the ANDROID arm of the top-level chain. Not reached by
        # any CI job today — the Android workflow passes
        # -DGAMECHAT_CLIENT_BUILD_TESTS=OFF and a hosted runner has no
        # device — but the #error at the top of test_mobile_video.cpp
        # fires the moment someone turns tests on for Android, and this
        # is the arm it is telling them to write. MediaCodecLayout.cpp
        # and MediaCodecAnnexB.cpp are already in the source list above.
        target_sources(test_mobile_video PRIVATE
            ${CMAKE_SOURCE_DIR}/src/voice/video/MediaCodecEncoder.cpp
            ${CMAKE_SOURCE_DIR}/src/voice/video/MediaCodecDecoder.cpp)
        target_compile_definitions(test_mobile_video PRIVATE
            BSFCHAT_HAVE_MEDIACODEC)
        target_link_libraries(test_mobile_video PRIVATE mediandk log)
    endif()
    if(BSFCHAT_HAVE_AOM)
        target_sources(test_mobile_video PRIVATE
            ${CMAKE_SOURCE_DIR}/src/voice/video/AomLosslessEncoder.cpp
            ${CMAKE_SOURCE_DIR}/src/voice/video/AomLosslessDecoder.cpp)
        target_compile_definitions(test_mobile_video PRIVATE BSFCHAT_HAVE_AOM)
        target_link_libraries(test_mobile_video PRIVATE aom)
        target_include_directories(test_mobile_video PRIVATE
            ${libaom_SOURCE_DIR} ${libaom_BINARY_DIR})
    endif()
    add_test(NAME test_mobile_video COMMAND test_mobile_video)
    set_tests_properties(test_mobile_video PROPERTIES
        TIMEOUT 60 ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# Android runtime-correctness guards. Everything they protect runs on a
# phone against a platform this machine does not have, so the checks are
# structural: the MediaProjection start ordering, the foreground-service
# start window, the Android 15 dataSync timeout handler, the API-30 gate on
# the mic/camera FGS types, the manifest's launchMode and intent filters,
# and the two constructors that were bringing Qt Multimedia up (and with it
# the camera/microphone prompts) on the sign-in screen.
#
# Structural, in the spirit of test_qml_hygiene: each case fails on the
# commit before its fix. They are NOT a substitute for hardware
# verification and do not claim any of this works on a device.
#
# AndroidNotifier.cpp is linked rather than only scanned so the
# degradation state machine (backgroundSyncActive / the timeout path) is
# actually executed; off Android every JNI body compiles out and the
# policy logic is what is left.
qt_add_executable(test_android_runtime
    test_android_runtime.cpp
    ${CMAKE_SOURCE_DIR}/src/core/AndroidNotifier.cpp
)
target_include_directories(test_android_runtime PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_android_runtime PRIVATE
    BSFCHAT_ANDROID_DIR="${CMAKE_SOURCE_DIR}/android"
    BSFCHAT_SRC_DIR="${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_android_runtime PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_android_runtime COMMAND test_android_runtime)

# The QImage -> QVideoFrame copy the macOS screen-share and camera paths
# use. A whole-image memcpy sheared every share whose width was not a
# multiple of four pixels (QVideoFrame pads lines to 16 bytes).
if(BSFCHAT_ENABLE_VOICE)
    qt_add_executable(test_image_to_video_frame test_image_to_video_frame.cpp)
    target_include_directories(test_image_to_video_frame PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(test_image_to_video_frame PRIVATE
        Qt6::Core Qt6::Gui Qt6::Multimedia Qt6::Test)
    add_test(NAME test_image_to_video_frame COMMAND test_image_to_video_frame)
endif()

# Q-S2: the formatted_body sanitiser, against the bypasses a hand-rolled
# filter usually misses. Pure string code, no GUI.
qt_add_executable(test_html_sanitizer
    test_html_sanitizer.cpp
    ${CMAKE_SOURCE_DIR}/src/util/HtmlSanitizer.cpp
)
target_include_directories(test_html_sanitizer PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_html_sanitizer PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_html_sanitizer COMMAND test_html_sanitizer)

# Other users' input never crashes the client or reaches the OS unchecked:
# wrong-typed event content (C-1), call capabilities (V-2), strict mxc URIs and
# the attachment allowlist (M-1), and the link scheme / spoofed-text policy
# (Q-S1). No server, no GUI.
qt_add_executable(test_untrusted_content
    test_untrusted_content.cpp
    ${CMAKE_SOURCE_DIR}/src/model/MessageModel.cpp
    ${CMAKE_SOURCE_DIR}/src/util/HtmlSanitizer.cpp
    ${CMAKE_SOURCE_DIR}/src/net/MediaTicketCache.cpp
    ${CMAKE_SOURCE_DIR}/src/model/ThreadFilterModel.cpp
    ${CMAKE_SOURCE_DIR}/src/util/MarkdownParser.cpp
    ${CMAKE_SOURCE_DIR}/src/util/MentionRenderer.cpp
)
target_include_directories(test_untrusted_content PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_untrusted_content PRIVATE
    bsfchat_protocol
    Qt6::Core Qt6::Test
)
add_test(NAME test_untrusted_content COMMAND test_untrusted_content)

# The push pusher registrar's state machine (docs/push-notifications.md):
# register, token rotation (new pusher first, then delete the old one),
# opt-out, sign-out, a server refusing our gateway or the names tier, and
# backoff on transient failures. A fake PushTransport plays the homeserver.
qt_add_executable(test_push_registrar
    test_push_registrar.cpp
    ${CMAKE_SOURCE_DIR}/src/net/PushRegistrar.cpp
)
target_include_directories(test_push_registrar PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_push_registrar PRIVATE Qt6::Core Qt6::Test)
add_test(NAME test_push_registrar COMMAND test_push_registrar)

# The composer's size check against the ceilings the server publishes
# (bsfchat.limits in /versions). Header-only logic, no GUI or network.
qt_add_executable(test_message_size_limits
    test_message_size_limits.cpp
)
target_include_directories(test_message_size_limits PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_message_size_limits PRIVATE
    bsfchat_protocol
    Qt6::Core Qt6::Test
)
add_test(NAME test_message_size_limits COMMAND test_message_size_limits)
