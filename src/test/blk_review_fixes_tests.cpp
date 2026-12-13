// Copyright (c) 2026 The TrollCoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
//
// Regression guards for the TrollCoin 3.0 review-fixes series:
//   1. Generation-guarded lock-free PoW hash cache under concurrent readers/invalidation.
//   2. PoW blocks rejecting unexpected coinstake-shaped transactions at vtx[2+].
//   3. CheckBlockSignature OP_RETURN legacy 2.x parity (single push <= 40 bytes, no trailing ops).
//   4. BIP-152 compact block PoS coinstake prefill (differential indices {0, 0} -> slots 0 and 1).
//   5. Null-safe GetAncestor() / LastCommonAncestor() on unlinked non-genesis indices.

#include <blockencodings.h>
#include <chain.h>
#include <chainparams.h>
#include <consensus/amount.h>
#include <consensus/merkle.h>
#include <consensus/validation.h>
#include <key.h>
#include <node/miner.h>
#include <pow.h>
#include <primitives/block.h>
#include <primitives/transaction.h>
#include <script/script.h>
#include <test/util/setup_common.h>
#include <txmempool.h>
#include <uint256.h>
#include <validation.h>

#include <boost/test/unit_test.hpp>

#include <atomic>
#include <memory>
#include <thread>
#include <vector>

BOOST_FIXTURE_TEST_SUITE(blk_review_fixes_tests, TestingSetup)

namespace {

CBlock MakeSignedOpReturnStakeBlock(const CKey& key, const CScript& vout1_script)
{
    CBlock block;
    block.nVersion = 1;
    block.hashPrevBlock = uint256::ONE;
    block.hashMerkleRoot = uint256::ONE;
    block.nTime = 1500000000;
    block.nBits = 0x1f00ffff;
    block.nNonce = 0;
    block.nFlags = CBlockIndex::BLOCK_PROOF_OF_STAKE;

    CMutableTransaction coinbase;
    coinbase.nTime = block.nTime;
    coinbase.vin.resize(1);
    coinbase.vin[0].prevout.SetNull();
    coinbase.vin[0].scriptSig = CScript() << 1 << OP_0;
    coinbase.vout.resize(1);
    coinbase.vout[0].SetEmpty();

    CMutableTransaction coinstake;
    coinstake.nTime = block.nTime;
    coinstake.vin.resize(1);
    coinstake.vin[0].prevout = COutPoint(Txid::FromUint256(uint256::ONE), 0);
    coinstake.vout.resize(2);
    coinstake.vout[0].SetEmpty();
    coinstake.vout[1].nValue = 0;
    coinstake.vout[1].scriptPubKey = vout1_script;

    block.vtx.push_back(MakeTransactionRef(std::move(coinbase)));
    block.vtx.push_back(MakeTransactionRef(std::move(coinstake)));
    block.InvalidateCache();

    key.Sign(block.GetHash(), block.vchBlockSig);
    return block;
}

} // namespace

BOOST_AUTO_TEST_CASE(pow_hash_cache_concurrent_invalidate)
{
    CBlockHeader header;
    header.nVersion = 1;
    header.hashPrevBlock = uint256::ONE;
    header.hashMerkleRoot = uint256::ONE;
    header.nTime = 1700000000;
    header.nBits = 0x1f00ffff;
    header.nNonce = 0;
    header.InvalidateCache();

    // Concurrent readers + copy constructors on an immutable header must agree
    // with an uncached reference hash.
    const uint256 expected_initial = [&]() {
        CBlockHeader fresh;
        fresh.nVersion = header.nVersion;
        fresh.hashPrevBlock = header.hashPrevBlock;
        fresh.hashMerkleRoot = header.hashMerkleRoot;
        fresh.nTime = header.nTime;
        fresh.nBits = header.nBits;
        fresh.nNonce = header.nNonce;
        return fresh.GetPoWHash();
    }();

    std::atomic<bool> mismatch{false};
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&]() {
            for (int i = 0; i < 64; ++i) {
                CBlockHeader copy(header);
                if (header.GetPoWHash() != expected_initial || copy.GetPoWHash() != expected_initial) {
                    mismatch.store(true);
                }
            }
        });
    }
    for (auto& th : readers) th.join();
    BOOST_CHECK(!mismatch.load());

    // Repeated invalidation + concurrent hashing across multiple distinct
    // header payloads (epochs) must never expose a mixed or stale cached hash.
    for (uint32_t epoch = 1; epoch <= 16; ++epoch) {
        header.nNonce = epoch * 10007u;
        header.InvalidateCache();
        CBlockHeader ref;
        ref.nVersion = header.nVersion;
        ref.hashPrevBlock = header.hashPrevBlock;
        ref.hashMerkleRoot = header.hashMerkleRoot;
        ref.nTime = header.nTime;
        ref.nBits = header.nBits;
        ref.nNonce = header.nNonce;
        const uint256 expected_epoch = ref.GetPoWHash();

        std::atomic<bool> epoch_mismatch{false};
        std::atomic<bool> stop{false};
        std::vector<std::thread> hammer;
        for (int t = 0; t < 3; ++t) {
            hammer.emplace_back([&]() {
                while (!stop.load(std::memory_order_acquire)) {
                    if (header.GetPoWHash() != expected_epoch) epoch_mismatch.store(true);
                    CBlockHeader copy(header);
                    if (copy.GetPoWHash() != expected_epoch) epoch_mismatch.store(true);
                }
            });
        }
        for (int i = 0; i < 8; ++i) {
            header.InvalidateCache();
            if (header.GetPoWHash() != expected_epoch) epoch_mismatch.store(true);
        }
        stop.store(true, std::memory_order_release);
        for (auto& th : hammer) th.join();
        BOOST_CHECK(!epoch_mismatch.load());
        BOOST_CHECK_EQUAL(header.GetPoWHash(), expected_epoch);
    }
}

BOOST_AUTO_TEST_CASE(pos_block_template_finalized_commitments_mainnet)
{
    LOCK(cs_main);
    Chainstate& active_chainstate = m_node.chainman->ActiveChainstate();
    CBlockIndex* tip = active_chainstate.m_chain.Tip();
    BOOST_REQUIRE(tip != nullptr);

    const int64_t stake_time = (tip->GetBlockTime() + 64) & ~Params().GetConsensus().nStakeTimestampMask;
    int64_t fees = -1;
    auto tmpl = node::BlockAssembler{active_chainstate, m_node.mempool.get()}.CreateNewPoSTemplate(stake_time, &fees);
    BOOST_REQUIRE(tmpl != nullptr);

    const CBlock& blk = tmpl->block;
    BOOST_CHECK_EQUAL(blk.nFlags, CBlockIndex::BLOCK_PROOF_OF_STAKE);
    BOOST_CHECK_EQUAL(blk.hashPrevBlock, tip->GetBlockHash());
    BOOST_CHECK_EQUAL(blk.nTime, static_cast<uint32_t>(stake_time));
    BOOST_CHECK_EQUAL(blk.nBits, GetNextTargetRequired(tip, Params().GetConsensus(), /*fProofOfStake=*/true));
    BOOST_REQUIRE(!blk.vtx.empty());
    BOOST_CHECK_EQUAL(blk.vtx[0]->nTime, static_cast<uint32_t>(stake_time));
    // SegWit is parked on mainnet, so coinbase holds only the single empty PoS output.
    BOOST_CHECK_EQUAL(blk.vtx[0]->vout.size(), 1U);
    BOOST_CHECK(blk.vtx[0]->vout[0].IsEmpty());
    BOOST_CHECK_EQUAL(GetWitnessCommitmentIndex(blk), NO_WITNESS_COMMITMENT);
    BOOST_CHECK_EQUAL(blk.hashMerkleRoot, BlockMerkleRoot(blk));
    BOOST_CHECK_EQUAL(fees, 0);
}

BOOST_FIXTURE_TEST_CASE(pos_block_template_witness_commitment_regtest, RegTestingSetup)
{
    LOCK(cs_main);
    Chainstate& active_chainstate = m_node.chainman->ActiveChainstate();
    CBlockIndex* tip = active_chainstate.m_chain.Tip();
    BOOST_REQUIRE(tip != nullptr);

    const int64_t stake_time = (tip->GetBlockTime() + 64) & ~Params().GetConsensus().nStakeTimestampMask;
    int64_t fees = -1;
    auto tmpl = node::BlockAssembler{active_chainstate, m_node.mempool.get()}.CreateNewPoSTemplate(stake_time, &fees);
    BOOST_REQUIRE(tmpl != nullptr);

    const CBlock& blk = tmpl->block;
    BOOST_CHECK_EQUAL(blk.nFlags, CBlockIndex::BLOCK_PROOF_OF_STAKE);
    BOOST_CHECK_EQUAL(blk.hashPrevBlock, tip->GetBlockHash());
    BOOST_CHECK_EQUAL(blk.nTime, static_cast<uint32_t>(stake_time));
    BOOST_CHECK_EQUAL(blk.nBits, GetNextTargetRequired(tip, Params().GetConsensus(), /*fProofOfStake=*/true));
    BOOST_REQUIRE(!blk.vtx.empty());
    BOOST_CHECK_EQUAL(blk.vtx[0]->nTime, static_cast<uint32_t>(stake_time));
    // On regtest SegWit activates at height 1, so coinbase carries empty vout[0]
    // plus the finalized witness commitment at vout[1].
    BOOST_CHECK_EQUAL(blk.vtx[0]->vout.size(), 2U);
    BOOST_CHECK(blk.vtx[0]->vout[0].IsEmpty());
    BOOST_CHECK_EQUAL(GetWitnessCommitmentIndex(blk), 1);
    BOOST_CHECK_EQUAL(blk.hashMerkleRoot, BlockMerkleRoot(blk));
    BOOST_CHECK_EQUAL(fees, 0);
}

BOOST_AUTO_TEST_CASE(pow_block_rejects_coinstake_at_vtx2)
{
    CBlock block;
    block.nVersion = 1;
    block.hashPrevBlock = uint256::ONE;
    block.hashMerkleRoot = uint256::ONE;
    block.nTime = 1500000000;
    block.nBits = 0x1f00ffff;
    block.nNonce = 0;

    CMutableTransaction coinbase;
    coinbase.nTime = block.nTime;
    coinbase.vin.resize(1);
    coinbase.vin[0].prevout.SetNull();
    coinbase.vout.resize(1);
    coinbase.vout[0].nValue = 1 * COIN;
    coinbase.vout[0].scriptPubKey = CScript() << OP_TRUE;

    CMutableTransaction regular;
    regular.nTime = block.nTime;
    regular.vin.resize(1);
    regular.vin[0].prevout = COutPoint(Txid::FromUint256(uint256::ONE), 0);
    regular.vout.resize(1);
    regular.vout[0].nValue = 1 * COIN;
    regular.vout[0].scriptPubKey = CScript() << OP_TRUE;

    CMutableTransaction rogue_coinstake;
    rogue_coinstake.nTime = block.nTime;
    rogue_coinstake.vin.resize(1);
    rogue_coinstake.vin[0].prevout = COutPoint(Txid::FromUint256(uint256::ONE), 1);
    rogue_coinstake.vout.resize(2);
    rogue_coinstake.vout[0].SetEmpty();
    rogue_coinstake.vout[1].nValue = 100 * COIN;
    rogue_coinstake.vout[1].scriptPubKey = CScript() << OP_TRUE;

    block.vtx.push_back(MakeTransactionRef(std::move(coinbase)));
    block.vtx.push_back(MakeTransactionRef(std::move(regular)));
    block.vtx.push_back(MakeTransactionRef(std::move(rogue_coinstake)));
    BOOST_REQUIRE(block.IsProofOfWork());
    BOOST_REQUIRE(block.vtx[2]->IsCoinStake());

    BlockValidationState state;
    LOCK(cs_main);
    BOOST_CHECK(!CheckBlock(block, state, Params().GetConsensus(), m_node.chainman->ActiveChainstate(),
                            /*fCheckPOW=*/false, /*fCheckMerkleRoot=*/false, /*fCheckSig=*/false));
    BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-cs-multiple");
}

BOOST_AUTO_TEST_CASE(check_block_sig_op_return_legacy_parity)
{
    CKey compressed_key;
    compressed_key.MakeNewKey(/*fCompressed=*/true);
    const std::vector<unsigned char> comp_pk{ToByteVector(compressed_key.GetPubKey())};
    BOOST_REQUIRE_EQUAL(comp_pk.size(), 33U);

    // 1. Valid legacy 2.x single-push OP_RETURN <33-byte compressed pubkey>.
    {
        CScript spk = CScript() << OP_RETURN << comp_pk;
        CBlock block = MakeSignedOpReturnStakeBlock(compressed_key, spk);
        BlockValidationState state;
        LOCK(cs_main);
        BOOST_CHECK(CheckBlock(block, state, Params().GetConsensus(), m_node.chainman->ActiveChainstate(),
                               /*fCheckPOW=*/false, /*fCheckMerkleRoot=*/false, /*fCheckSig=*/true));
    }

    // 2. Trailing opcode after pubkey push (rejected by legacy 2.x Solver).
    {
        CScript spk = CScript() << OP_RETURN << comp_pk << OP_1;
        CBlock block = MakeSignedOpReturnStakeBlock(compressed_key, spk);
        BlockValidationState state;
        LOCK(cs_main);
        BOOST_CHECK(!CheckBlock(block, state, Params().GetConsensus(), m_node.chainman->ActiveChainstate(),
                                /*fCheckPOW=*/false, /*fCheckMerkleRoot=*/false, /*fCheckSig=*/true));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-blk-signature");
    }

    // 3. 65-byte uncompressed pubkey exceeds legacy 40-byte OP_RETURN relay limit.
    {
        CKey uncompressed_key;
        uncompressed_key.MakeNewKey(/*fCompressed=*/false);
        const std::vector<unsigned char> uncomp_pk{ToByteVector(uncompressed_key.GetPubKey())};
        BOOST_REQUIRE_EQUAL(uncomp_pk.size(), 65U);
        CScript spk = CScript() << OP_RETURN << uncomp_pk;
        CBlock block = MakeSignedOpReturnStakeBlock(uncompressed_key, spk);
        BlockValidationState state;
        LOCK(cs_main);
        BOOST_CHECK(!CheckBlock(block, state, Params().GetConsensus(), m_node.chainman->ActiveChainstate(),
                                /*fCheckPOW=*/false, /*fCheckMerkleRoot=*/false, /*fCheckSig=*/true));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-blk-signature");
    }
}

BOOST_AUTO_TEST_CASE(compact_block_pos_prefills_coinstake)
{
    CKey key;
    key.MakeNewKey(true);
    CScript p2pk = CScript() << ToByteVector(key.GetPubKey()) << OP_CHECKSIG;
    CBlock block = MakeSignedOpReturnStakeBlock(key, p2pk);

    // Add a regular 3rd transaction that should be short-id encoded, not prefilled.
    CMutableTransaction regular;
    regular.nTime = block.nTime;
    regular.vin.resize(1);
    regular.vin[0].prevout = COutPoint(Txid::FromUint256(uint256::ONE), 2);
    regular.vout.resize(1);
    regular.vout[0].nValue = 1 * COIN;
    regular.vout[0].scriptPubKey = CScript() << OP_TRUE;
    block.vtx.push_back(MakeTransactionRef(std::move(regular)));

    BOOST_REQUIRE(block.IsProofOfStake());
    CBlockHeaderAndShortTxIDs cmpct(block);
    BOOST_CHECK_EQUAL(cmpct.BlockTxCount(), 3U);

    PartiallyDownloadedBlock partial(m_node.mempool.get(), m_node.chainman.get());
    BOOST_CHECK_EQUAL(partial.InitData(cmpct, {}), READ_STATUS_OK);
    // Both coinbase (0) and coinstake (1) must be prefilled immediately.
    BOOST_CHECK(partial.IsTxAvailable(0));
    BOOST_CHECK(partial.IsTxAvailable(1));
    BOOST_CHECK(!partial.IsTxAvailable(2));
}

BOOST_AUTO_TEST_CASE(unlinked_chain_ancestor_returns_null)
{
    CBlockIndex genesis;
    genesis.nHeight = 0;
    genesis.pprev = nullptr;

    CBlockIndex unlinked;
    unlinked.nHeight = 5;
    unlinked.pprev = nullptr;

    BOOST_CHECK(unlinked.GetAncestor(0) == nullptr);
    BOOST_CHECK(LastCommonAncestor(&unlinked, &genesis) == nullptr);
    BOOST_CHECK(LastCommonAncestor(nullptr, &genesis) == nullptr);
    BOOST_CHECK(LastCommonAncestor(&genesis, nullptr) == nullptr);
}

BOOST_AUTO_TEST_SUITE_END()
