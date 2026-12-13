// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2022 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_PRIMITIVES_BLOCK_H
#define BITCOIN_PRIMITIVES_BLOCK_H

#include <primitives/transaction.h>
#include <serialize.h>
#include <uint256.h>
#include <util/time.h>

#include <atomic>
#include <cstring>

/** Nodes collect new transactions into a block, hash them into a hash tree,
 * and scan through nonce values to make the block's hash satisfy proof-of-work
 * requirements.  When they solve the proof-of-work, they broadcast the block
 * to everyone and the block is added to the block chain.  The first transaction
 * in the block is a special one that creates a new coin owned by the creator
 * of the block.
 */
class CBlockHeader
{
public:
    // header
    int32_t nVersion;
    uint256 hashPrevBlock;
    uint256 hashMerkleRoot;
    uint32_t nTime;
    uint32_t nBits;
    uint32_t nNonce;

    // peercoin: A copy from CBlockIndex.nFlags from other clients. We need this information because we are using headers-first syncronization.
    uint32_t nFlags;

    // Memory-only cache of the scrypt identity/PoW hash (see GetPoWHash()). Node-local,
    // consensus-invisible. Generation-guarded atomic seqlock keeps concurrent readers,
    // publishers, copies, and invalidations race-free without a mutex:
    // - m_pow_hash_gen is monotonically bumped by InvalidateCache().
    // - m_pow_hash_state is 0 (empty), odd ((g << 1) | 1) while a single writer is
    //   updating m_pow_hash_words, or even (g << 1) when published for generation g.
    mutable std::atomic<uint64_t> m_pow_hash_gen{1};
    mutable std::atomic<uint64_t> m_pow_hash_state{0};
    mutable std::atomic<uint64_t> m_pow_hash_words[4]{};

    CBlockHeader()
    {
        SetNull();
    }

    // Explicit copy/move (the atomic member deletes the implicit ones); propagate the
    // cached hash. Any in-place field mutation must invalidate via InvalidateCache().
    CBlockHeader(const CBlockHeader& o) { AssignFrom(o); }
    CBlockHeader(CBlockHeader&& o) noexcept { AssignFrom(o); }
    CBlockHeader& operator=(const CBlockHeader& o) { if (this != &o) AssignFrom(o); return *this; }
    CBlockHeader& operator=(CBlockHeader&& o) noexcept { if (this != &o) AssignFrom(o); return *this; }

    SERIALIZE_METHODS(CBlockHeader, obj)
    {
        READWRITE(obj.nVersion, obj.hashPrevBlock, obj.hashMerkleRoot, obj.nTime, obj.nBits, obj.nNonce);

        // peercoin: do not serialize nFlags when computing hash
        if (!(s.GetType() & SER_GETHASH) && s.GetType() & SER_POSMARKER)
            READWRITE(obj.nFlags);

        // A freshly-deserialized header must recompute its hash.
        SER_READ(obj, obj.InvalidateCache());
    }

    void SetNull()
    {
        nVersion = 0;
        hashPrevBlock.SetNull();
        hashMerkleRoot.SetNull();
        nTime = 0;
        nBits = 0;
        nNonce = 0;
        nFlags = 0;
        InvalidateCache();
    }

    // Clear the cached PoW hash; call after any in-place mutation of header fields.
    // Bumps the generation without touching m_pow_hash_state so an active writer's
    // exclusive odd-state bit can never be broken by a concurrent invalidation.
    void InvalidateCache() const { m_pow_hash_gen.fetch_add(1, std::memory_order_acq_rel); }

    bool IsNull() const
    {
        return (nBits == 0);
    }

    uint256 GetHash() const;

    uint256 GetPoWHash() const;

    NodeSeconds Time() const
    {
        return NodeSeconds{std::chrono::seconds{nTime}};
    }

    int64_t GetBlockTime() const
    {
        return (int64_t)nTime;
    }

private:
    bool ReadCachedPoWHash(uint256& out) const
    {
        static_assert(sizeof(uint256) == 4 * sizeof(uint64_t));
        const uint64_t g1 = m_pow_hash_gen.load(std::memory_order_acquire);
        const uint64_t s1 = m_pow_hash_state.load(std::memory_order_acquire);
        if (s1 == 0 || (s1 & 1u) != 0 || s1 != (g1 << 1)) return false;
        uint64_t words[4];
        for (int i = 0; i < 4; ++i) {
            words[i] = m_pow_hash_words[i].load(std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint64_t s2 = m_pow_hash_state.load(std::memory_order_acquire);
        const uint64_t g2 = m_pow_hash_gen.load(std::memory_order_acquire);
        if (s2 != s1 || g2 != g1) return false;
        std::memcpy(out.begin(), words, sizeof(words));
        return true;
    }

    // Shared body of copy/move: copy the plain fields and propagate the cached hash.
    // Precondition: caller holds exclusive access to *this (the destination), since
    // header fields are plain non-atomic data. Source `o` may be shared concurrently.
    void AssignFrom(const CBlockHeader& o)
    {
        nVersion = o.nVersion;
        hashPrevBlock = o.hashPrevBlock;
        hashMerkleRoot = o.hashMerkleRoot;
        nTime = o.nTime;
        nBits = o.nBits;
        nNonce = o.nNonce;
        nFlags = o.nFlags;
        uint256 cached;
        if (o.ReadCachedPoWHash(cached)) {
            uint64_t words[4];
            std::memcpy(words, cached.begin(), sizeof(words));
            const uint64_t g = m_pow_hash_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
            m_pow_hash_state.store((g << 1) | 1u, std::memory_order_release);
            // Pair with ReadCachedPoWHash()'s acquire fence for uniform seqlock ordering.
            std::atomic_thread_fence(std::memory_order_release);
            for (int i = 0; i < 4; ++i) {
                m_pow_hash_words[i].store(words[i], std::memory_order_relaxed);
            }
            m_pow_hash_state.store(g << 1, std::memory_order_release);
        } else {
            InvalidateCache();
        }
    }
};


class CBlock : public CBlockHeader
{
public:
    // network and disk
    std::vector<CTransactionRef> vtx;

    // network and disk
    std::vector<unsigned char> vchBlockSig;

    // Memory-only flags for caching expensive checks
    mutable bool fChecked;                            // CheckBlock()
    mutable bool m_checked_witness_commitment{false}; // CheckWitnessCommitment()
    mutable bool m_checked_merkle_root{false};        // CheckMerkleRoot()

    CBlock()
    {
        SetNull();
    }

    CBlock(const CBlockHeader &header)
    {
        SetNull();
        *(static_cast<CBlockHeader*>(this)) = header;
    }

    SERIALIZE_METHODS(CBlock, obj)
    {
        READWRITE(AsBase<CBlockHeader>(obj), obj.vtx, obj.vchBlockSig);
    }

    void SetNull()
    {
        CBlockHeader::SetNull();
        vtx.clear();
        vchBlockSig.clear();
        fChecked = false;
        m_checked_witness_commitment = false;
        m_checked_merkle_root = false;
    }

    CBlockHeader GetBlockHeader() const
    {
        CBlockHeader block;
        block.nVersion       = nVersion;
        block.hashPrevBlock  = hashPrevBlock;
        block.hashMerkleRoot = hashMerkleRoot;
        block.nTime          = nTime;
        block.nBits          = nBits;
        block.nNonce         = nNonce;
        block.nFlags         = nFlags;
        return block;
    }

    // two types of block: proof-of-work or proof-of-stake
    bool IsProofOfStake() const
    {
        return (vtx.size() > 1 && vtx[1]->IsCoinStake());
    }

    bool IsProofOfWork() const
    {
        return !IsProofOfStake();
    }

    std::string ToString() const;
};

/** Describes a place in the block chain to another node such that if the
 * other node doesn't have the same branch, it can find a recent common trunk.
 * The further back it is, the further before the fork it may be.
 */
struct CBlockLocator
{
    /** Historically CBlockLocator's version field has been written to network
     * streams as the negotiated protocol version and to disk streams as the
     * client version, but the value has never been used.
     *
     * Hard-code to the highest protocol version ever written to a network stream.
     * SerParams can be used if the field requires any meaning in the future,
     **/
    static constexpr int DUMMY_VERSION = 70016;

    std::vector<uint256> vHave;

    CBlockLocator() {}

    explicit CBlockLocator(std::vector<uint256>&& have) : vHave(std::move(have)) {}

    SERIALIZE_METHODS(CBlockLocator, obj)
    {
        int nVersion = DUMMY_VERSION;
        READWRITE(nVersion);
        READWRITE(obj.vHave);
    }

    void SetNull()
    {
        vHave.clear();
    }

    bool IsNull() const
    {
        return vHave.empty();
    }
};

#endif // BITCOIN_PRIMITIVES_BLOCK_H
