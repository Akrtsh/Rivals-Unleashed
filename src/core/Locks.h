// SPDX-License-Identifier: MIT
#pragma once

#include <windows.h>

namespace ru {

class SrwSharedLock {
public:
    explicit SrwSharedLock(SRWLOCK& lock) noexcept : m_lock(lock) {
        AcquireSRWLockShared(&m_lock);
    }
    ~SrwSharedLock() noexcept {
        ReleaseSRWLockShared(&m_lock);
    }
    SrwSharedLock(const SrwSharedLock&) = delete;
    SrwSharedLock& operator=(const SrwSharedLock&) = delete;

private:
    SRWLOCK& m_lock;
};

class SrwExclusiveLock {
public:
    explicit SrwExclusiveLock(SRWLOCK& lock) noexcept : m_lock(lock) {
        AcquireSRWLockExclusive(&m_lock);
    }
    ~SrwExclusiveLock() noexcept {
        ReleaseSRWLockExclusive(&m_lock);
    }
    SrwExclusiveLock(const SrwExclusiveLock&) = delete;
    SrwExclusiveLock& operator=(const SrwExclusiveLock&) = delete;

private:
    SRWLOCK& m_lock;
};

} // namespace ru
