#include "audio_sink.hpp"

#include "timetransle/shared/log.hpp"
#include "timetransle/shared/win_handle.hpp"

#include <sddl.h>

#pragma warning(push, 0)
#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_NODE_GRAPH
#define MA_NO_ENGINE
#define MA_NO_GENERATION
#include "miniaudio.h"
#pragma warning(pop)

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <system_error>
#include <thread>

namespace timetransle::controller {
namespace {

constexpr std::size_t kReadBufferSize = 4096;
constexpr ma_uint32 kRingCapacityFrames = 4096;
constexpr ma_uint32 kBufferedFrameLimit = 2600;
struct StreamFormat {
    ma_uint32 sample_rate{};
    ma_uint16 channels{};
    ma_uint16 bits_per_sample{};
    bool is_float{};
};

std::uint16_t read_u16(const std::uint8_t* bytes) {
    const auto value = static_cast<std::uint32_t>(bytes[0]) |
                       (static_cast<std::uint32_t>(bytes[1]) << 8U);
    return static_cast<std::uint16_t>(value);
}

std::uint32_t read_u32(const std::uint8_t* bytes) {
    return static_cast<std::uint32_t>(bytes[0]) |
           (static_cast<std::uint32_t>(bytes[1]) << 8U) |
           (static_cast<std::uint32_t>(bytes[2]) << 16U) |
           (static_cast<std::uint32_t>(bytes[3]) << 24U);
}

bool same_format(const StreamFormat& left, const StreamFormat& right) {
    return left.sample_rate == right.sample_rate && left.channels == right.channels &&
           left.bits_per_sample == right.bits_per_sample && left.is_float == right.is_float;
}

}  // namespace

struct AudioSink::Impl {
    UniqueHandle pipe;
    UniqueHandle stop_event;
    UniqueHandle io_event;
    UniqueHandle flush_event;
    std::atomic<std::uint64_t> flush_generation{0};
    std::atomic<std::uint64_t> reader_generation{0};
    std::atomic<bool> pipe_connected{false};
    std::thread reader;

    ma_device device{};
    ma_pcm_rb ring{};
    bool device_initialized{};
    bool device_started{};
    bool ring_initialized{};
    bool audio_format_valid{};
    StreamFormat audio_format{};

    std::mutex audio_mutex;
    std::atomic<bool> paused{false};
    bool callback_was_paused{};

    bool start(const std::wstring& pipe_name) {
        if (reader.joinable()) return false;

        reader_generation.store(flush_generation.load());
        stop_event.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        io_event.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        flush_event.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!stop_event.valid() || !io_event.valid() || !flush_event.valid()) {
            log_line("audio", "Cannot create pipe events");
            stop();
            return false;
        }

        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:(A;;GA;;;AU)S:(ML;;NW;;;LW)", SDDL_REVISION_1, &descriptor, nullptr)) {
            log_line("audio", "Cannot create pipe security descriptor");
            stop();
            return false;
        }

        SECURITY_ATTRIBUTES security_attributes{};
        security_attributes.nLength = static_cast<DWORD>(sizeof(security_attributes));
        security_attributes.lpSecurityDescriptor = descriptor;
        security_attributes.bInheritHandle = FALSE;
        const HANDLE pipe_handle = CreateNamedPipeW(
            pipe_name.c_str(), PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, 0, 16384, 0, &security_attributes);
        LocalFree(descriptor);
        if (pipe_handle == INVALID_HANDLE_VALUE) {
            log_line("audio", "Cannot create audio pipe");
            stop();
            return false;
        }

        pipe.reset(pipe_handle);
        try {
            reader = std::thread([this] { read_loop(); });
        } catch (const std::system_error&) {
            log_line("audio", "Cannot start audio pipe reader");
            stop();
            return false;
        }
        return true;
    }

    void stop() {
        if (stop_event.valid()) SetEvent(stop_event.get());
        if (pipe.valid()) CancelIoEx(pipe.get(), nullptr);
        if (reader.joinable()) reader.join();
        pipe.reset();
        flush_event.reset();
        io_event.reset();
        stop_event.reset();
    }

    bool stopping() const {
        return WaitForSingleObject(stop_event.get(), 0) == WAIT_OBJECT_0;
    }

    bool connect_pipe(OVERLAPPED& overlapped) {
        ResetEvent(overlapped.hEvent);
        overlapped.Offset = 0;
        overlapped.OffsetHigh = 0;
        if (ConnectNamedPipe(pipe.get(), &overlapped)) return true;

        const DWORD error = GetLastError();
        if (error == ERROR_PIPE_CONNECTED) return true;
        if (error != ERROR_IO_PENDING) return false;

        HANDLE wait_handles[] = {stop_event.get(), overlapped.hEvent};
        const DWORD wait_result = WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
        if (wait_result == WAIT_OBJECT_0) {
            CancelIoEx(pipe.get(), &overlapped);
            DWORD transferred = 0;
            GetOverlappedResult(pipe.get(), &overlapped, &transferred, TRUE);
            return false;
        }
        if (wait_result == WAIT_OBJECT_0 + 1) {
            DWORD transferred = 0;
            return GetOverlappedResult(pipe.get(), &overlapped, &transferred, FALSE) != FALSE;
        }

        CancelIoEx(pipe.get(), &overlapped);
        DWORD transferred = 0;
        GetOverlappedResult(pipe.get(), &overlapped, &transferred, TRUE);
        return false;
    }

    bool read_some(OVERLAPPED& overlapped, std::uint8_t* buffer, DWORD capacity, DWORD& bytes_read,
                   bool payload = false) {
        ResetEvent(overlapped.hEvent);
        overlapped.Offset = 0;
        overlapped.OffsetHigh = 0;
        bytes_read = 0;
        if (ReadFile(pipe.get(), buffer, capacity, nullptr, &overlapped)) {
            return GetOverlappedResult(pipe.get(), &overlapped, &bytes_read, FALSE) != FALSE &&
                   bytes_read != 0;
        }

        if (GetLastError() != ERROR_IO_PENDING) return false;
        // Completed reads take priority. Consume all queued bytes before acknowledging a flush.
        HANDLE wait_handles[] = {stop_event.get(), overlapped.hEvent, flush_event.get()};
        const DWORD wait_result = WaitForMultipleObjects(payload ? 3 : 2, wait_handles, FALSE, INFINITE);
        if (wait_result == WAIT_OBJECT_0 + 2) {
            CancelIoEx(pipe.get(), &overlapped);
            if (!GetOverlappedResult(pipe.get(), &overlapped, &bytes_read, TRUE) &&
                GetLastError() != ERROR_OPERATION_ABORTED) return false;
            bytes_read = 0;
            return true;
        }
        if (wait_result == WAIT_OBJECT_0) {
            CancelIoEx(pipe.get(), &overlapped);
            GetOverlappedResult(pipe.get(), &overlapped, &bytes_read, TRUE);
            return false;
        }
        if (wait_result == WAIT_OBJECT_0 + 1) {
            return GetOverlappedResult(pipe.get(), &overlapped, &bytes_read, FALSE) != FALSE &&
                   bytes_read != 0;
        }

        CancelIoEx(pipe.get(), &overlapped);
        GetOverlappedResult(pipe.get(), &overlapped, &bytes_read, TRUE);
        return false;
    }

    bool read_exact(OVERLAPPED& overlapped, std::uint8_t* destination, std::size_t size) {
        std::size_t offset = 0;
        while (offset < size) {
            const DWORD requested = static_cast<DWORD>(size - offset);
            DWORD bytes_read = 0;
            if (!read_some(overlapped, destination + offset, requested, bytes_read)) return false;
            offset += static_cast<std::size_t>(bytes_read);
        }
        return true;
    }

    bool skip_bytes(OVERLAPPED& overlapped, std::uint32_t size) {
        std::array<std::uint8_t, kReadBufferSize> discard{};
        while (size != 0) {
            const DWORD requested = static_cast<DWORD>(std::min<std::uint32_t>(
                size, static_cast<std::uint32_t>(discard.size())));
            DWORD bytes_read = 0;
            if (!read_some(overlapped, discard.data(), requested, bytes_read)) return false;
            size -= bytes_read;
        }
        return true;
    }

    bool read_wave_header(OVERLAPPED& overlapped, StreamFormat& format) {
        std::array<std::uint8_t, 12> riff_header{};
        if (!read_exact(overlapped, riff_header.data(), riff_header.size()) ||
            std::memcmp(riff_header.data(), "RIFF", 4) != 0 ||
            std::memcmp(riff_header.data() + 8, "WAVE", 4) != 0) {
            return false;
        }

        bool have_format = false;
        while (!stopping()) {
            std::array<std::uint8_t, 8> chunk_header{};
            if (!read_exact(overlapped, chunk_header.data(), chunk_header.size())) return false;
            const std::uint32_t chunk_size = read_u32(chunk_header.data() + 4);

            if (std::memcmp(chunk_header.data(), "data", 4) == 0) return have_format;

            if (std::memcmp(chunk_header.data(), "fmt ", 4) == 0) {
                if (chunk_size < 16) return false;
                std::array<std::uint8_t, 40> fmt{};
                const std::uint32_t bytes_to_read = std::min<std::uint32_t>(
                    chunk_size, static_cast<std::uint32_t>(fmt.size()));
                if (!read_exact(overlapped, fmt.data(), bytes_to_read)) return false;
                if (!skip_bytes(overlapped, chunk_size - bytes_to_read)) return false;
                if ((chunk_size & 1U) != 0U) {
                    std::uint8_t padding = 0;
                    if (!read_exact(overlapped, &padding, 1)) return false;
                }

                std::uint16_t format_tag = read_u16(fmt.data());
                format.channels = read_u16(fmt.data() + 2);
                format.sample_rate = read_u32(fmt.data() + 4);
                const std::uint16_t block_align = read_u16(fmt.data() + 12);
                format.bits_per_sample = read_u16(fmt.data() + 14);
                if (format_tag == 0xFFFEU) {
                    if (chunk_size < 40) return false;
                    format_tag = read_u16(fmt.data() + 24);
                }

                format.is_float = format_tag == 3;
                const bool supported_encoding =
                    (format_tag == 1 && format.bits_per_sample == 16) ||
                    (format_tag == 3 && format.bits_per_sample == 32);
                const std::uint16_t bytes_per_sample =
                    static_cast<std::uint16_t>(format.bits_per_sample / 8U);
                if (!supported_encoding || format.sample_rate == 0 ||
                    (format.channels != 1 && format.channels != 2) ||
                    block_align != format.channels * bytes_per_sample) {
                    return false;
                }
                have_format = true;
                continue;
            }

            if (!skip_bytes(overlapped, chunk_size)) return false;
            if ((chunk_size & 1U) != 0U) {
                std::uint8_t padding = 0;
                if (!read_exact(overlapped, &padding, 1)) return false;
            }
        }
        return false;
    }

    static std::int16_t decode_sample(const std::uint8_t* bytes, const StreamFormat& format) {
        if (!format.is_float) return std::bit_cast<std::int16_t>(read_u16(bytes));

        const float sample = std::bit_cast<float>(read_u32(bytes));
        if (!std::isfinite(sample)) return 0;
        const float clamped = std::clamp(sample, -1.0F, 1.0F);
        const float scale = clamped < 0.0F ? 32768.0F : 32767.0F;
        return static_cast<std::int16_t>(clamped * scale);
    }

    void queue_frames(const std::int16_t* frames, ma_uint32 frame_count) {
        std::lock_guard lock(audio_mutex);
        if (!ring_initialized || reader_generation.load() != flush_generation.load()) return;

        const ma_uint32 buffered = ma_pcm_rb_available_read(&ring);
        const ma_uint32 excess = buffered + frame_count > kBufferedFrameLimit
                                     ? std::min(buffered, buffered + frame_count - kBufferedFrameLimit)
                                     : 0;
        if (excess != 0) ma_pcm_rb_seek_read(&ring, excess);

        ma_uint32 written = 0;
        while (written < frame_count) {
            ma_uint32 block_frames = frame_count - written;
            void* destination = nullptr;
            if (ma_pcm_rb_acquire_write(&ring, &block_frames, &destination) != MA_SUCCESS ||
                block_frames == 0) {
                break;
            }
            const std::size_t sample_offset = static_cast<std::size_t>(written) * 2U;
            const std::size_t sample_count = static_cast<std::size_t>(block_frames) * 2U;
            std::memcpy(destination, frames + sample_offset, sample_count * sizeof(std::int16_t));
            if (ma_pcm_rb_commit_write(&ring, block_frames) != MA_SUCCESS) break;
            written += block_frames;
        }
    }

    void process_payload(const StreamFormat& format, const std::uint8_t* input, DWORD bytes,
                         std::array<std::uint8_t, 8>& carry, std::size_t& carry_size) {
        const std::size_t frame_bytes =
            static_cast<std::size_t>(format.channels) * (format.bits_per_sample / 8U);
        std::array<std::uint8_t, kReadBufferSize + 8> combined{};
        std::memcpy(combined.data(), carry.data(), carry_size);
        std::memcpy(combined.data() + carry_size, input, bytes);
        const std::size_t total_bytes = carry_size + static_cast<std::size_t>(bytes);
        const std::size_t complete_bytes = total_bytes - total_bytes % frame_bytes;
        carry_size = total_bytes - complete_bytes;
        if (carry_size != 0) {
            std::memcpy(carry.data(), combined.data() + complete_bytes, carry_size);
        }

        if (paused.load(std::memory_order_relaxed)) return;
        std::array<std::int16_t, 4096> converted{};
        const std::size_t frame_count = complete_bytes / frame_bytes;
        const std::size_t bytes_per_sample = format.bits_per_sample / 8U;
        for (std::size_t frame = 0; frame < frame_count; ++frame) {
            const std::uint8_t* source = combined.data() + frame * frame_bytes;
            const std::int16_t left = decode_sample(source, format);
            const std::int16_t right = format.channels == 2
                                           ? decode_sample(source + bytes_per_sample, format)
                                           : left;
            converted[frame * 2U] = left;
            converted[frame * 2U + 1U] = right;
        }
        if (frame_count != 0) queue_frames(converted.data(), static_cast<ma_uint32>(frame_count));
    }

    static void data_callback(ma_device* device, void* output, const void*, ma_uint32 frame_count) {
        auto* self = static_cast<Impl*>(device->pUserData);
        self->process_output(static_cast<std::int16_t*>(output), frame_count);
    }

    ma_uint32 read_ring_frames(std::int16_t* destination, ma_uint32 requested_frames) {
        std::lock_guard lock(audio_mutex);
        if (!ring_initialized) return 0;

        ma_uint32 copied = 0;
        while (copied < requested_frames) {
            const ma_uint32 available = ma_pcm_rb_available_read(&ring);
            const ma_uint32 requested = std::min(requested_frames - copied, available);
            if (requested == 0) break;

            ma_uint32 block_frames = requested;
            void* source = nullptr;
            if (ma_pcm_rb_acquire_read(&ring, &block_frames, &source) != MA_SUCCESS ||
                block_frames == 0) {
                break;
            }
            const std::size_t sample_offset = static_cast<std::size_t>(copied) * 2U;
            const std::size_t sample_count = static_cast<std::size_t>(block_frames) * 2U;
            std::memcpy(destination + sample_offset, source, sample_count * sizeof(std::int16_t));
            if (ma_pcm_rb_commit_read(&ring, block_frames) != MA_SUCCESS) break;
            copied += block_frames;
        }
        return copied;
    }

    void drain_ring() {
        std::lock_guard lock(audio_mutex);
        if (!ring_initialized) return;
        const ma_uint32 available = ma_pcm_rb_available_read(&ring);
        if (available != 0) ma_pcm_rb_seek_read(&ring, available);
    }

    bool flush() {
        const auto generation = flush_generation.fetch_add(1) + 1;
        drain_ring();
        if (!pipe.valid() || !pipe_connected.load(std::memory_order_acquire)) {
            reader_generation.store(generation);
            return true;
        }
        SetEvent(flush_event.get());
        const auto deadline = GetTickCount64() + 200;
        while (reader.joinable() && !stopping() && pipe_connected.load(std::memory_order_acquire) &&
               reader_generation.load() != generation && GetTickCount64() < deadline) Sleep(1);
        drain_ring();
        return reader_generation.load() == generation || !pipe_connected.load(std::memory_order_acquire);
    }

    void process_output(std::int16_t* output, ma_uint32 frame_count) {
        const std::size_t output_bytes = static_cast<std::size_t>(frame_count) * 2U *
                                         sizeof(std::int16_t);
        std::memset(output, 0, output_bytes);
        if (!ring_initialized) return;

        if (paused.load(std::memory_order_relaxed)) {
            drain_ring();
            callback_was_paused = true;
            return;
        }
        if (callback_was_paused) {
            drain_ring();
            callback_was_paused = false;
        }
        read_ring_frames(output, frame_count);
    }

    void destroy_audio() {
        if (device_started) {
            ma_device_stop(&device);
            device_started = false;
        }
        if (device_initialized) {
            ma_device_uninit(&device);
            device_initialized = false;
        }
        {
            std::lock_guard lock(audio_mutex);
            if (ring_initialized) {
                ma_pcm_rb_uninit(&ring);
                ring_initialized = false;
            }
        }
        audio_format_valid = false;
        callback_was_paused = false;
    }

    bool configure_audio(const StreamFormat& format) {
        if (audio_format_valid && device_started && same_format(audio_format, format)) {
            drain_ring();
            return true;
        }
        destroy_audio();

        {
            std::lock_guard lock(audio_mutex);
            if (ma_pcm_rb_init(ma_format_s16, 2, kRingCapacityFrames, nullptr, nullptr, &ring) !=
                MA_SUCCESS) {
                log_line("audio", "Cannot initialize audio buffer, audio will be discarded");
                return false;
            }
            ring_initialized = true;
        }

        ma_device_config device_config = ma_device_config_init(ma_device_type_playback);
        device_config.playback.format = ma_format_s16;
        device_config.playback.channels = 2;
        device_config.sampleRate = format.sample_rate;
        device_config.periodSizeInMilliseconds = 10;
        device_config.periods = 3;
        device_config.dataCallback = data_callback;
        device_config.pUserData = this;
        if (ma_device_init(nullptr, &device_config, &device) != MA_SUCCESS) {
            log_line("audio", "No playback device, audio will be discarded");
            destroy_audio();
            return false;
        }
        device_initialized = true;
        audio_format = format;
        audio_format_valid = true;
        if (ma_device_start(&device) != MA_SUCCESS) {
            log_line("audio", "Cannot start playback device, audio will be discarded");
            destroy_audio();
            return false;
        }
        device_started = true;
        return true;
    }

    void read_loop() {
        OVERLAPPED overlapped{};
        overlapped.hEvent = io_event.get();
        std::array<std::uint8_t, kReadBufferSize> input{};

        while (!stopping()) {
            if (!connect_pipe(overlapped)) {
                if (stopping()) break;
                DisconnectNamedPipe(pipe.get());
                continue;
            }

            StreamFormat format{};
            if (read_wave_header(overlapped, format)) {
                const bool audio_ready = configure_audio(format);
                reader_generation.store(flush_generation.load());
                pipe_connected.store(true, std::memory_order_release);
                std::array<std::uint8_t, 8> carry{};
                std::size_t carry_size = 0;
                while (!stopping()) {
                    DWORD bytes_read = 0;
                    if (!read_some(overlapped, input.data(), static_cast<DWORD>(input.size()),
                                   bytes_read, true)) {
                        break;
                    }
                    if (!bytes_read || reader_generation.load() != flush_generation.load()) {
                        carry_size = 0;
                        if (!bytes_read) reader_generation.store(flush_generation.load());
                        continue;
                    }
                    if (audio_ready) process_payload(format, input.data(), bytes_read, carry, carry_size);
                }
                pipe_connected.store(false, std::memory_order_release);
            }

            DisconnectNamedPipe(pipe.get());
        }

        destroy_audio();
    }
};

AudioSink::AudioSink() : impl_(std::make_unique<Impl>()) {}
AudioSink::~AudioSink() { stop(); }

bool AudioSink::start(const std::wstring& pipe_name) {
    return impl_->start(pipe_name);
}

void AudioSink::stop() {
    if (impl_) impl_->stop();
}

bool AudioSink::flush() {
    return impl_->flush();
}

void AudioSink::set_paused(bool is_paused) {
    impl_->paused.store(is_paused, std::memory_order_relaxed);
}

}  // namespace timetransle::controller
