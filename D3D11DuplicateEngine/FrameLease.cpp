#include "pch.h"
#include "FrameLease.h"
#include "CaptureFramePool.h"

#include <cassert> // for assert
#include <cstdint> // for std::int32_t, std::uint64_t
#include <utility> // for std::exchange

FrameLease::~FrameLease() noexcept
{
    Reset();
}

FrameLease::FrameLease(FrameLease&& other) noexcept
    : m_pool(std::exchange(other.m_pool, nullptr))
    , m_handle(std::exchange(other.m_handle, CapturedFrameHandle{}

))
{

}
FrameLease& FrameLease::operator=(FrameLease&& other) noexcept
{
    if (this == &other)
    {
        return *this;
    }

    // 현재 사용권을 먼저 반납한 뒤 상대의 사용권을 인계받는다.
    Reset();

    m_pool = std::exchange(other.m_pool, nullptr);
    m_handle = std::exchange(other.m_handle, CapturedFrameHandle{});

    return *this;
}

FrameLease::operator bool() const noexcept
{
    return m_pool != nullptr &&
        m_handle.texture != nullptr &&
        m_handle.leaseId != 0;
}

ID3D11Texture2D* FrameLease::GetTexture() const noexcept
{
    return m_handle.texture;
}

std::int32_t FrameLease::GetSlotId() const noexcept
{
    return m_handle.slotId;
}

std::uint64_t FrameLease::GetFrameId() const noexcept
{
    return m_handle.frameId;
}

std::uint64_t FrameLease::GetGeneration() const noexcept
{
    return m_handle.generation;
}

void FrameLease::Reset() noexcept
{
    // 객체를 먼저 비워 반복 호출 시 같은 사용권을 반납하지 않게 한다.
    CaptureFramePool* pool = std::exchange(m_pool, nullptr);
    CapturedFrameHandle handle = std::exchange(m_handle, CapturedFrameHandle{});

    if (!pool)
    {
        return;
    }

    const bool released = pool->ReleaseFrame(handle);

    // 내부에서 발급한 사용권의 반납 실패는 수명 또는 소유권 규칙 위반이다.
    assert(released);
    (void)released;
}

FrameLease::FrameLease(CaptureFramePool& pool, CapturedFrameHandle handle) noexcept
    : m_pool(&pool)
    , m_handle(handle)
{

}
