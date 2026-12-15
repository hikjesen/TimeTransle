#pragma once

#include <memory>
#include <string>

namespace timetransle::controller {

class AudioSink {
public:
    AudioSink();
    ~AudioSink();
    AudioSink(const AudioSink&) = delete;
    AudioSink& operator=(const AudioSink&) = delete;

    bool start(const std::wstring& pipe_name);
    void stop();
    bool flush();
    void set_paused(bool paused);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace timetransle::controller
