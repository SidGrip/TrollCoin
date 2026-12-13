// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2019 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <primitives/block.h>

#include <hash.h>
#include <tinyformat.h>
#include <util/strencodings.h>
#include <crypto/common.h>
#include <crypto/scrypt.h>

uint256 CBlockHeader::GetHash() const
{
    // Legacy headers (nVersion<=6): identity hash is the cached scrypt hash. v>6 uses
    // sha256d (uncached; never on the live chain).
    if (nVersion > 6)
        return (CHashWriter{} << *this).GetHash();
    return GetPoWHash();
}

uint256 CBlockHeader::GetPoWHash() const
{
    uint256 cached;
    if (ReadCachedPoWHash(cached)) return cached;

    const uint64_t g = m_pow_hash_gen.load(std::memory_order_acquire);
    uint256 thash;
    scrypt_1024_1_1_256(BEGIN(nVersion), BEGIN(thash));

    // Only publish if the header has not been invalidated during scrypt and no
    // other writer currently holds the exclusive odd-state bit.
    if (m_pow_hash_gen.load(std::memory_order_acquire) != g) return thash;
    uint64_t cur = m_pow_hash_state.load(std::memory_order_acquire);
    if ((cur & 1u) == 0 && cur != (g << 1)) {
        const uint64_t writing = (g << 1) | 1u;
        if (m_pow_hash_state.compare_exchange_strong(cur, writing, std::memory_order_acq_rel, std::memory_order_acquire)) {
            // Pair with ReadCachedPoWHash()'s acquire fence ([atomics.fences]):
            // any reader whose relaxed word load observes a store below is
            // guaranteed to see the odd writing state (or a later state) on its
            // closing state check, preventing mixed-snapshot reads.
            std::atomic_thread_fence(std::memory_order_release);
            uint64_t words[4];
            std::memcpy(words, thash.begin(), sizeof(words));
            for (int i = 0; i < 4; ++i) {
                m_pow_hash_words[i].store(words[i], std::memory_order_relaxed);
            }
            const uint64_t final_state = (m_pow_hash_gen.load(std::memory_order_acquire) == g) ? (g << 1) : 0u;
            m_pow_hash_state.store(final_state, std::memory_order_release);
        }
    }
    return thash;
}

std::string CBlock::ToString() const
{
    std::stringstream s;
    s << strprintf("CBlock(hash=%s, ver=0x%08x, hashPrevBlock=%s, hashMerkleRoot=%s, nTime=%u, nBits=%08x, nNonce=%u, nFlags=%08x, vtx=%u, vchBlockSig=%s)\n",
        GetHash().ToString(),
        nVersion,
        hashPrevBlock.ToString(),
        hashMerkleRoot.ToString(),
        nTime, nBits, nNonce,
        nFlags, vtx.size(),
        HexStr(vchBlockSig));
    for (const auto& tx : vtx) {
        s << "  " << tx->ToString() << "\n";
    }
    return s.str();
}
