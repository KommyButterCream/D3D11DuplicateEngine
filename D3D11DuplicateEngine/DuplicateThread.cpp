#include "pch.h"
#include "DuplicateThread.h"
#include "D3D11DuplicateEngine_Impl.h"

#include <chrono>       // for std::chrono::steady_clock, std::chrono::duration, std::chrono::duration_cast, std::chrono::ceil
#include <cstdint>      // for std::int64_t, std::uint64_t
#include <new>          // for std::bad_alloc
#include <ratio>        // for std::ratio
#include <stop_token>   // for std::stop_token, std::stop_callback
#include <system_error> // for std::system_error
#include <thread>       // for std::jthread

#include "../../../Module/Core/Concurrency/WaitableTimer.h"

DuplicateThread::DuplicateThread(D3D11DuplicateEngine_Impl& engine) noexcept
    : m_engine(engine)
{
}

DuplicateThread::~DuplicateThread()
{
    // 엔진과 종료 이벤트가 유효한 동안 스레드를 종료한다.
    Stop();
}

void DuplicateThread::HandleDeleter::operator()(HANDLE handle) const noexcept
{
    // 소유 중인 Win32 커널 핸들을 해제한다.
    ::CloseHandle(handle);
}

bool DuplicateThread::Start()
{
    // 종료 이벤트를 준비하고 캡처 작업을 수행할 스레드를 생성한다.
    if (m_thread.joinable())
    {
        return false;
    }

    // 종료 신호는 스레드가 끝날 때까지 유지한다.
    m_stopEvent.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));

    if (!m_stopEvent)
    {
        return false;
    }

    try
    {
        m_thread = std::jthread(
            [this](std::stop_token stopToken)
            {
                Run(stopToken);
            });
    }
    catch (const std::system_error&)
    {
        m_stopEvent.reset();

        return false;
    }
    catch (const std::bad_alloc&)
    {
        m_stopEvent.reset();

        return false;
    }

    return true;
}

void DuplicateThread::Stop()
{
    // 종료 요청을 전달하고 작업 스레드가 완전히 종료될 때까지 기다린다.
    if (m_thread.joinable())
    {
        m_thread.request_stop();
        m_thread.join();
    }

    m_stopEvent.reset();
}

bool DuplicateThread::IsJoinable() const noexcept
{
    // 생성된 스레드가 아직 join되지 않았는지 확인한다.
    return m_thread.joinable();
}

HANDLE DuplicateThread::GetStopEvent() const noexcept
{
    // Win32 대기 함수에서 사용할 종료 이벤트를 반환한다.
    return m_stopEvent.get();
}

void DuplicateThread::Run(std::stop_token stopToken)
{
    // 캡처 예정 시각에 맞춰 화면을 획득하고 종료 요청 또는 오류 시 실행을 마친다.
    using Clock = std::chrono::steady_clock;
    using WaitableTimer = Core::Concurrency::WaitableTimer;
    using TimerTick = std::chrono::duration<std::int64_t, std::ratio<1, 10'000'000>>;

    ::SetThreadDescription(::GetCurrentThread(), L"DuplicateThread");

    // 종료 요청이 발생하면 Win32 대기 중인 스레드를 깨운다.
    std::stop_callback onStop(
        stopToken,
        [stopEvent = m_stopEvent.get()]() noexcept
        {
            ::SetEvent(stopEvent);
        });

    if (stopToken.stop_requested())
    {
        return;
    }

    const std::uint64_t fps = m_engine.GetTargetFps();

    if (fps == 0 || fps > 240)
    {
        m_engine.EnterFaulted(E_INVALIDARG);
        return;
    }

    WaitableTimer timer;

    if (!timer.IsValid())
    {
        m_engine.EnterFaulted(E_FAIL);
        return;
    }

    // 목표 FPS에 해당하는 캡처 주기를 정밀한 시간 단위로 계산한다.
    const auto capturePeriod =
        std::chrono::duration_cast<Clock::duration>(
            std::chrono::duration<double>(1.0 / static_cast<double>(fps)));

    // 첫 프레임은 별도의 타이머 대기 없이 즉시 획득한다.
    auto nextCapture = Clock::now();

    while (!stopToken.stop_requested())
    {
        const auto now = Clock::now();

        if (now < nextCapture)
        {
            // 다음 캡처까지 남은 시간을 Win32 타이머의 100ns 단위로 변환한다.
            const auto remaining = nextCapture - now;
            const auto delay = std::chrono::ceil<TimerTick>(remaining);

            if (!timer.SignalAfter100ns(delay.count()))
            {
                m_engine.EnterFaulted(E_FAIL);
                break;
            }

            const WaitableTimer::WaitResult waitResult = timer.Wait(m_stopEvent.get());

            if (waitResult == WaitableTimer::WaitResult::Stopped)
            {
                break;
            }

            if (waitResult != WaitableTimer::WaitResult::Signaled)
            {
                m_engine.EnterFaulted(E_FAIL);
                break;
            }
        }

        if (stopToken.stop_requested())
        {
            break;
        }

        // 현재 데스크톱 프레임을 획득하고 공유 풀에 발행한다.
        m_engine.ProcessCaptureFrame(stopToken);

        if (m_engine.IsFaulted())
        {
            break;
        }

        // 처리 시간에 의한 주기 오차가 누적되지 않도록 예정 시각을 기준으로 계산한다.
        nextCapture += capturePeriod;

        const auto completedAt = Clock::now();

        if (nextCapture < completedAt)
        {
            // 이미 지나간 캡처 예정 시각은 건너뛴다.
            const auto missedPeriods = (completedAt - nextCapture) / capturePeriod;

            nextCapture += (missedPeriods + 1) * capturePeriod;
        }
    }
}