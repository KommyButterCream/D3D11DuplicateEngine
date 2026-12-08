#pragma once

#include <array> // for std::array
#include <atomic> // for std::atomic_uint64_t
#include <condition_variable> // for std::condition_variable
#include <cstddef> // for std::size_t
#include <cstdint> // for std::int32_t, std::uint64_t
#include <mutex> // for std::mutex, std::lock_guard

#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include "CommonTypes.h"
#include "FrameLease.h"

// GPU 리소스와 슬롯 사용권을 소유한다.
// 실행 중에는 상태 변경을 잠그며, 리소스 생성·해제는 닫힌 풀에서 수행한다.
class CaptureFramePool
{
public:
    CaptureFramePool() = default;
    ~CaptureFramePool() = default;

    CaptureFramePool(const CaptureFramePool&) = delete;
    CaptureFramePool& operator=(const CaptureFramePool&) = delete;
    CaptureFramePool(CaptureFramePool&&) = delete;
    CaptureFramePool& operator=(CaptureFramePool&&) = delete;

public:
    // 버퍼 풀의 슬롯 수량
    static constexpr std::size_t SlotCount = 4;

    // 미반납 상태로 유지할 수 있는 사용권의 최대 개수
    static constexpr std::size_t MaxLeases = 64;

    // 슬롯을 사용하는 소비자의 사용권, 사용중이니 덮어쓰지 말라는 기록
    struct Lease
    {
        std::int32_t slotId = -1;
        std::uint64_t frameId = 0;
        std::uint64_t generation = 0;   // 이전 실행에서 받은 Lease 와 구분하기 위한 generation
        std::uint64_t leaseId = 0;
        bool operator==(const Lease&) const noexcept = default;
    };

    // 리소스와 사용 회차 관리
    HRESULT CreateResources(ID3D11Device& device, UINT width, UINT height);
    HRESULT DestroyResources();
    bool Begin();
    void Close();
    void Drain();

    // 생산자: 예약, GPU 복사, 완료 확인, 발행
    std::int32_t Reserve();
    void CancelReservation(std::int32_t index);
    HRESULT AcquireSlotMutex(std::int32_t slotId, DWORD timeoutMs);
    HRESULT SubmitCopy(ID3D11DeviceContext& context, std::int32_t slotId, ID3D11Texture2D& source);
    HRESULT ReleaseSlotMutex(std::int32_t slotId);
    HRESULT CheckCopyCompleted(ID3D11DeviceContext& context, std::int32_t slotId);
    bool Publish(std::int32_t index, const DXGI_OUTDUPL_FRAME_INFO& frameInfo = {});

    // 소비자 사용권 획득과 내부 사용권 기록 처리
    [[nodiscard]] FrameLease AcquireLease();
    Lease Acquire();

    template <typename ReleaseResource>
    bool Release(const Lease& lease, ReleaseResource releaseResource)
    {
        // 상황에 따른 적절한 release 함수가 수행되도록 템플릿 형태로 람다식을 받는다.
        // 
        // 소비자 사용권 반납
        std::lock_guard<std::mutex> lock(m_mutex);
        if (lease.leaseId == 0 || lease.generation != m_generation)
        {
            // lease 가 빈 칸이 아니고 generation 유효성 확인
            return false;
        }

        for (Lease& entry : m_leases)
        {
            // 반환할 lease 정보와 일치하는 것을 찾는다.
            if (!(entry == lease))
            {
                continue;
            }

            // 찾았으면 입력받은 람다식 반납 함수 출
            if (!releaseResource(entry.slotId))
            {
                return false;
            }

            // 해당 슬롯 참조를 감소시키고 lease 정보를 빈 칸으로 만든다.
            --m_slots[entry.slotId].references;
            entry = {};

            if (--m_leaseCount == 0)
            {
                // 모든 리스가 반납되었으면 알림
                m_drained.notify_all();
            }

            return true;
        }

        return false;
    }

    // 공유 리소스 조회
    HANDLE GetSharedHandle(std::size_t index) const noexcept;

private:
    friend class FrameLease;

    using CapturedFrameHandle = FrameLease::CapturedFrameHandle;

    // nullptr 을 빈 값으로 사용하는 NT 공유 HANDLE 의 소유 타입
    // 복사 금지, 소멸할 때 보유한 Handle 을 자동으로 닫는다.
    using SharedTextureHandle = Microsoft::WRL::Wrappers::HandleT<Microsoft::WRL::Wrappers::HandleTraits::HANDLENullTraits>;

    struct CapturedFrameSlot
    {
        SharedTextureHandle sharedHandle;                   // 다른 D3D11 device에서 이 리소스를 열 때 사용하는 NT 공유 핸들

        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;    // 캡처 화면이 복사될 텍스처
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyedMutex; // 서로 다른 device의 해당 리소스 접근 동기화
        Microsoft::WRL::ComPtr<ID3D11Query> copyDoneQuery;  // 생산자가 제출한 GPU 복사 완료를 확인

        DXGI_OUTDUPL_FRAME_INFO frameInfo = {};             // 해당 프레임의 DXGI 정보
    };

    struct Slot
    {
        std::uint64_t frameId = 0;
        std::size_t references = 0;
        bool busy = false;
    };

    CapturedFrameHandle AcquireFrame();
    bool ReleaseFrame(CapturedFrameHandle& handle);

    inline static std::atomic_uint64_t s_generation = 0;
    std::mutex m_mutex;
    std::condition_variable m_drained;

    std::array<Slot, SlotCount> m_slots = {};             // 사용 상태
    std::array<Lease, MaxLeases> m_leases = {};           // Lease 리스트, 최대 MaxLeases 대여 가능
    std::array<CapturedFrameSlot, SlotCount> m_resources; // GPU 리소스

    std::size_t m_leaseCount = 0;
    std::uint64_t m_generation = 0;
    std::uint64_t m_frameId = 0;
    std::uint64_t m_nextLeaseId = 0;

    std::int32_t m_latest = -1;      // 복사가 완료되어 소비 가능한 최신 프레임 인덱스 번호
    bool m_open = false;
};
