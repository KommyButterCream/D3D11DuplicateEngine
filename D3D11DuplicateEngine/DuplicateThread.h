#pragma once

#include <Windows.h>

#include <memory>     // for std::unique_ptr
#include <stop_token> // for std::stop_token
#include <thread>     // for std::jthread

class D3D11DuplicateEngine_Impl;

// 캡처 주기에 맞춰 데스크톱 프레임을 획득하도록 엔진을 실행한다.
// 종료 요청 시 타이머와 GPU 작업 대기를 해제하고 스레드 종료를 기다린다.
class DuplicateThread final
{
public:
    explicit DuplicateThread(D3D11DuplicateEngine_Impl& engine) noexcept;

    ~DuplicateThread();

    DuplicateThread(const DuplicateThread&) = delete;
    DuplicateThread& operator=(const DuplicateThread&) = delete;
    DuplicateThread(DuplicateThread&&) = delete;
    DuplicateThread& operator=(DuplicateThread&&) = delete;

public:
    bool Start();
    void Stop();

    bool IsJoinable() const noexcept;
    HANDLE GetStopEvent() const noexcept;

private:
    void Run(std::stop_token stopToken);

private:
    struct HandleDeleter
    {
        void operator()(HANDLE handle) const noexcept;
    };

    using UniqueHandle = std::unique_ptr<void, HandleDeleter>;

private:
    D3D11DuplicateEngine_Impl& m_engine;

    UniqueHandle m_stopEvent;
    std::jthread m_thread;
};