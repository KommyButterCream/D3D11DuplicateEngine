#include "pch.h"
#include "D3D11DuplicateThread.h"
#include "D3D11DuplicateEngine.h"

#include "../../../Module/Core/Concurrency/WaitableTimer.h"

D3D11DuplicateThread::D3D11DuplicateThread(D3D11DuplicateEngine* duplicateEngine)
	: Core::Concurrency::ThreadBase(L"D3D11CaptureThread")
	, m_duplicateEngine(duplicateEngine)
{
}

void D3D11DuplicateThread::Run()
{
    using WaitableTimer = Core::Concurrency::WaitableTimer;

    if (!m_duplicateEngine)
    {
        return;
    }

    // 실행 중에는 변경되지 않으므로 시작할 때 한 번만 읽는다.
    const uint64_t fps = m_duplicateEngine->GetTargetFps();
    if (fps == 0 || fps > 240)
    {
        m_duplicateEngine->EnterFaulted(CaptureEventCode::Faulted, E_INVALIDARG);
        return;
    }

    WaitableTimer timer;
    if (!timer.IsValid())
    {
        m_duplicateEngine->EnterFaulted(CaptureEventCode::Faulted, E_FAIL);
        return;
    }

    // 밀리초 단위로 올림하여 요청보다 짧은 주기가 되지 않게 한다.
    const uint32_t periodMs = static_cast<uint32_t>((1000ULL + fps - 1) / fps);

    // Watiable Timer 를 사용하여 프레임 드랍 없이 균일하게 프레임을 캡쳐하도록 한다.
    if (!timer.SignalEvery(0.0, periodMs))
    {
        m_duplicateEngine->EnterFaulted(CaptureEventCode::Faulted, E_FAIL);
        return;
    }

    while (!IsStopRequested())
    {
        const WaitableTimer::WaitResult waitResult = timer.Wait(GetStopEvent());

        if (waitResult == WaitableTimer::WaitResult::Stopped)
        {
            break;
        }

        if (waitResult != WaitableTimer::WaitResult::Signaled)
        {
            m_duplicateEngine->EnterFaulted(CaptureEventCode::Faulted, E_FAIL);

            break;
        }

        // 프레임 획득 및 처리
        m_duplicateEngine->ProcessCaptureFrame();

        if (m_duplicateEngine->IsFaulted())
        {
            break;
        }
    }
}