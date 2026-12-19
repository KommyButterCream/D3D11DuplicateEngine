#pragma once

#include "CommonTypes.h"
#include "FrameLease.h"

#include <cstdint> // for std::uint32_t, std::uint64_t
#include <memory> // for std::unique_ptr

class D3D11DuplicateEngine_Impl;
class ID3D11ImmediateContextGate;

using FrameCallback = void (*)(void* userData);

// 호스트가 제공한 캡처 전용 device로 화면을 발행한다. 내부 구현은 DLL에 숨긴다.
// 초기화 → 콜백 등록 → 시작 → 정지 → 소비자 사용권 반납 → 종료 순서로 사용한다.
// 수명 제어와 콜백 등록은 호스트 한 스레드에서 직렬화한다.
// 프레임/상태 조회도 객체 소멸과 동시에 호출하지 않는다.
class D3D11DuplicateEngine
{
public:
	D3D11_DUPLICATE_ENGINE_API D3D11DuplicateEngine();
	// 소멸 시 Shutdown을 수행한다. 미반납 FrameLease가 있으면 기다린다.
	D3D11_DUPLICATE_ENGINE_API ~D3D11DuplicateEngine();
	D3D11DuplicateEngine(const D3D11DuplicateEngine&) = delete;
	D3D11DuplicateEngine& operator=(const D3D11DuplicateEngine&) = delete;

	// 장치는 COM 참조로 유지한다. 같은 Immediate Context를 쓰는 모든 사용자가 게이트를 공유한다.
	// 게이트는 Shutdown 완료까지 빌리며 캡처 전용 단일 스레드 사용 시에만 nullptr을 전달한다.
	D3D11_DUPLICATE_ENGINE_API bool Initialize(
	    ID3D11Device* device,
	    const CaptureConfig& config,
	    ID3D11ImmediateContextGate* contextGate);
	// 콜백에서 호출하지 않는다. 소비 큐를 배출한 뒤 호출하며 남은 lease 반납을 기다린다.
	D3D11_DUPLICATE_ENGINE_API void Shutdown();

	// 초기화 후 Idle에서 시작한다. 반환값은 스레드 생성 성공 여부다.
	// StopThread 이후에는 Shutdown/Initialize가 필요하다. 콜백에서 정지하지 않는다.
	D3D11_DUPLICATE_ENGINE_API bool StartThread();
	D3D11_DUPLICATE_ENGINE_API void StopThread();

	// 풀은 항상 NT 공유 텍스처로 생성된다.
	// 소비자는 OpenSharedResource1과 keyed mutex 키 0을 사용한다.
	D3D11_DUPLICATE_ENGINE_API std::uint32_t GetFramePoolCount() const noexcept;
	// 빌린 핸들이므로 CloseHandle하지 않는다. 조회·등록은 Shutdown과 직렬화한다.
	D3D11_DUPLICATE_ENGINE_API HANDLE GetFramePoolSharedHandle(std::uint32_t slot) const noexcept;

	// GPU 복사가 완료된 프레임을 발행한 뒤 캡처 스레드에서 호출한다.
	// 알림 자체는 프레임 사용권을 전달하지 않는다. 필요하면 별도로 획득한다.
	// 콜백은 짧게 처리하고, 예외를 밖으로 전달하지 않는다.
	// userData는 캡처 스레드 종료까지 유효해야 한다.
	// 두 콜백 등록 함수는 수명 호출과 같은 호스트 스레드에서 호출한다.
	// 스레드 객체가 있으면 등록 변경을 거부하고 DXGI_ERROR_INVALID_CALL을 기록한다.
	D3D11_DUPLICATE_ENGINE_API void SetFrameCaptureCallback(FrameCallback funcCallback, void* userData) noexcept;

	// 접근/장치 상실 시 Faulted로 전환하고 통지한다. 자동 복구하지 않는다.
	D3D11_DUPLICATE_ENGINE_API void SetCaptureEventCallback(CaptureEventCallback funcCallback, void* userData) noexcept;

	// 최신 프레임의 사용권을 반환한다. 획득 실패 시 빈 객체를 반환한다.
	// 이 스레드가 보유한 사용권은 Shutdown 호출 전에 반납해야 한다.
	[[nodiscard]] D3D11_DUPLICATE_ENGINE_API FrameLease AcquireLatestFrame();

	// 초기화 또는 실행 중 기록된 마지막 오류를 조회한다.
	D3D11_DUPLICATE_ENGINE_API HRESULT GetLastCaptureError() const noexcept;

	// 초기화 시 지정한 목표 캡처 FPS.
	D3D11_DUPLICATE_ENGINE_API std::uint64_t GetTargetFps() const noexcept;

	// IsInitialized는 리소스 초기화 여부다. Idle은 초기화 전 또는 실행하지 않는 상태다.
	// 상태 조회는 스냅샷이며, 여러 조회값의 원자적 일치를 보장하지 않는다.
	D3D11_DUPLICATE_ENGINE_API bool IsInitialized() const noexcept;
	D3D11_DUPLICATE_ENGINE_API CaptureState GetCaptureState() const noexcept;
	D3D11_DUPLICATE_ENGINE_API bool IsFaulted() const noexcept;

	D3D11_DUPLICATE_ENGINE_API bool IsImmediateContextGateEnabled() const;

	// 현재 장치 어댑터의 모니터 수. 초기화 전에는 0을 반환한다.
	D3D11_DUPLICATE_ENGINE_API std::uint32_t GetOutputCount() const;

	// 실제 복제 대상으로 선택한 출력 정보를 복사한다. Monitor는 빌린 핸들이다.
	// 초기화 후 Shutdown 전에 수명 제어 스레드에서 조회한다.
	[[nodiscard]] D3D11_DUPLICATE_ENGINE_API bool GetOutputDescription(DXGI_OUTPUT_DESC& description) const noexcept;

	// 해상도 변경은 Shutdown 후 Initialize로 적용한다.
	D3D11_DUPLICATE_ENGINE_API std::uint32_t GetOutputWidth() const noexcept;
	D3D11_DUPLICATE_ENGINE_API std::uint32_t GetOutputHeight() const noexcept;

	// 빌린 device 포인터다. 호출자가 Release하지 않으며 Shutdown 이후 사용하지 않는다.
	D3D11_DUPLICATE_ENGINE_API ID3D11Device1* GetD3DDevice() const;

private:
	std::unique_ptr<D3D11DuplicateEngine_Impl> m_impl;
};
