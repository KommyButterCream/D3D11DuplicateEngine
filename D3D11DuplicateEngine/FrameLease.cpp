#include "pch.h"
#include "FrameLease.h"
#include "CaptureFramePool.h"

#include <cstdio> // for std::fprintf, stderr
#include <cassert> // for assert
#include <cstdint> // for std::int32_t, std::uint64_t
#include <utility> // for std::exchange

FrameLease::FrameLease(
    CaptureFramePool& pool, 
    ID3D11Texture2D* texture,
    std::int32_t slotId, 
    std::uint64_t frameId,
    std::uint64_t generation,
    std::uint64_t leaseId) noexcept
    : m_pool(&pool)
    , m_texture(texture)
    , m_slotId(slotId)
    , m_frameId(frameId)
    , m_generation(generation)
    , m_leaseId(leaseId)
{
}

FrameLease::~FrameLease() noexcept
{
    Reset();
}

FrameLease::FrameLease(FrameLease&& other) noexcept
    : m_pool(std::exchange(other.m_pool, nullptr))
    , m_texture(std::exchange(other.m_texture, nullptr))
    , m_slotId(std::exchange(other.m_slotId, -1))
    , m_frameId(std::exchange(other.m_frameId, 0))
    , m_generation(std::exchange(other.m_generation, 0))
    , m_leaseId(std::exchange(other.m_leaseId, 0))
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
    m_texture = std::exchange(other.m_texture, nullptr);
    m_slotId = std::exchange(other.m_slotId, -1);
    m_frameId = std::exchange(other.m_frameId, 0);
    m_generation = std::exchange(other.m_generation, 0);
    m_leaseId = std::exchange(other.m_leaseId, 0);

    return *this;
}

FrameLease::operator bool() const noexcept
{
    return m_pool != nullptr && m_texture != nullptr && m_leaseId != 0;
}

ID3D11Texture2D* FrameLease::GetTexture() const noexcept
{
    return m_texture;
}

std::int32_t FrameLease::GetSlotId() const noexcept
{
    return m_slotId;
}

std::uint64_t FrameLease::GetFrameId() const noexcept
{
    return m_frameId;
}

std::uint64_t FrameLease::GetGeneration() const noexcept
{
    return m_generation;
}

void FrameLease::Reset() noexcept
{
    // 먼저 소유권을 분리해 같은 사용권을 중복 반납하지 않는다.
    CaptureFramePool* pool = std::exchange(m_pool, nullptr);

    if (pool)
    {
        const bool released = pool->ReleaseLease(*this);
        // 반납 실패는 수명 또는 소유권 규칙 위반이다.
        if (!released)
        {
            pool->Close();
            std::fprintf(stderr, "CaptureFramePool::ReleaseLease failed: generation=%llu slot=%d frame=%llu lease=%llu\n",
                static_cast<unsigned long long>(m_generation), m_slotId,
                static_cast<unsigned long long>(m_frameId), static_cast<unsigned long long>(m_leaseId));
            ::OutputDebugStringW(L"CaptureFramePool::ReleaseLease failed. Capture pool closed.\n");
            assert(released);
        }
    }

    m_texture = nullptr;
    m_slotId = -1;
    m_frameId = 0;
    m_generation = 0;
    m_leaseId = 0;
}
