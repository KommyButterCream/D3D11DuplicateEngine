#pragma once

#include <array> // for std::array
#include <atomic> // for std::atomic_uint64_t
#include <condition_variable> // for std::condition_variable
#include <cstddef> // for std::size_t
#include <cstdint> // for std::int32_t, std::uint64_t
#include <mutex> // for std::mutex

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

    // 리소스와 사용 회차 관리
    HRESULT CreateResources(ID3D11Device& device, UINT width, UINT height);
    HRESULT DestroyResources();
    bool Begin();
    void Close();
    void Drain();

    // 생산자: 예약, GPU 복사, 완료 확인, 발행
    std::int32_t Reserve();
    void CancelReservation(std::int32_t index);
    HRESULT LockSlotTexture(std::int32_t slotId, DWORD timeoutMs);
    HRESULT SubmitCopy(ID3D11DeviceContext& context, std::int32_t slotId, ID3D11Texture2D& source);
    HRESULT UnlockSlotTexture(std::int32_t slotId);
    HRESULT CheckCopyCompleted(ID3D11DeviceContext& context, std::int32_t slotId);
    bool Publish(std::int32_t index);

    // 발행된 최신 프레임의 사용권을 확보한다. 실패하면 빈 객체를 반환한다.
    [[nodiscard]] FrameLease AcquireLatestLease();

    // 공유 리소스 조회
    HANDLE GetSharedHandle(std::size_t index) const noexcept;

private:
    friend class FrameLease;

    // 슬롯을 사용하는 소비자의 사용권, 사용중이니 덮어쓰지 말라는 기록
    struct LeaseRecord
    {
        std::int32_t slotId = -1;
        std::uint64_t frameId = 0;
        std::uint64_t generation = 0;   // 이전 실행에서 받은 Lease 와 구분하기 위한 generation
        std::uint64_t leaseId = 0;
        bool operator==(const LeaseRecord&) const noexcept = default;
    };

    // nullptr 을 빈 값으로 사용하는 NT 공유 HANDLE 의 소유 타입
    // 복사 금지, 소멸할 때 보유한 Handle 을 자동으로 닫는다.
    using SharedTextureHandle = Microsoft::WRL::Wrappers::HandleT<Microsoft::WRL::Wrappers::HandleTraits::HANDLENullTraits>;

    struct CapturedFrameSlot
    {
        SharedTextureHandle sharedHandle;                   // 다른 D3D11 device에서 이 리소스를 열 때 사용하는 NT 공유 핸들

        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;    // 캡처 화면이 복사될 텍스처
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyedMutex; // 서로 다른 device의 해당 리소스 접근 동기화
        Microsoft::WRL::ComPtr<ID3D11Query> copyDoneQuery;  // 생산자가 제출한 GPU 복사 완료를 확인
    };

    struct Slot
    {
        std::uint64_t frameId = 0;
        std::size_t references = 0;
        bool busy = false;
    };

    bool ReleaseLease(const FrameLease& lease);

    inline static std::atomic_uint64_t s_generation = 0;
    std::mutex m_mutex;
    std::condition_variable m_drained;

    // 리소스는 별도로 보관, 사용 상태 정보만 관리
    std::array<Slot, SlotCount> m_slots = {};  

    // 개별 발급 내역(LeaseRecord)을 보관해서 잘못된 반납이 참조 수를 감소시키는 것을 방지
    // 슬롯 수량 보다 많은 이유는 같은 프레임을 여러 번 획득할 수 있기 때문
    // 같은 리소스에 대해 화면 표시, 영상 처리, 저장 작업 등을 수행될 것을 고려.
    // 각 FrameLease 는 별도로 관리하기 위해 수량을 넉넉히 사용.
    // 소비자가 반환을 할 때 까지 리소스의 수명을 유지시키기 위해 사용.
    std::array<LeaseRecord, MaxLeases> m_leases = {};     

    // Texture, Keyed Mutex, CompletionEvent 등 리소스 관리 
    std::array<CapturedFrameSlot, SlotCount> m_resources; 

    std::size_t m_leaseCount = 0;
    std::uint64_t m_generation = 0;
    std::uint64_t m_frameId = 0;
    std::uint64_t m_nextLeaseId = 0;

    std::int32_t m_latest = -1;      // 복사가 완료되어 소비 가능한 최신 프레임 인덱스 번호
    bool m_open = false;
};
