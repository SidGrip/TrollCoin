// Copyright (c) 2020-2021 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <key.h>
#include <key_io.h>
#include <script/descriptor.h>
#include <script/solver.h>
#include <test/util/setup_common.h>
#include <wallet/scriptpubkeyman.h>
#include <wallet/wallet.h>
#include <wallet/test/util.h>

#include <boost/test/unit_test.hpp>

namespace wallet {
BOOST_FIXTURE_TEST_SUITE(scriptpubkeyman_tests, BasicTestingSetup)

// Test LegacyScriptPubKeyMan::CanProvide behavior, making sure it returns true
// for recognized scripts even when keys may not be available for signing.
BOOST_AUTO_TEST_CASE(CanProvide)
{
    // Set up wallet and keyman variables.
    CWallet wallet(m_node.chain.get(), "", CreateMockableWalletDatabase());
    LegacyScriptPubKeyMan& keyman = *wallet.GetOrCreateLegacyScriptPubKeyMan();

    // Make a 1 of 2 multisig script
    std::vector<CKey> keys(2);
    std::vector<CPubKey> pubkeys;
    for (CKey& key : keys) {
        key.MakeNewKey(true);
        pubkeys.emplace_back(key.GetPubKey());
    }
    CScript multisig_script = GetScriptForMultisig(1, pubkeys);
    CScript p2sh_script = GetScriptForDestination(ScriptHash(multisig_script));
    SignatureData data;

    // Verify the p2sh(multisig) script is not recognized until the multisig
    // script is added to the keystore to make it solvable
    BOOST_CHECK(!keyman.CanProvide(p2sh_script, data));
    keyman.AddCScript(multisig_script);
    BOOST_CHECK(keyman.CanProvide(p2sh_script, data));
}

BOOST_AUTO_TEST_CASE(DescriptorP2PKCoinstakeAndFilterInventory)
{
    CWallet wallet(m_node.chain.get(), "", CreateMockableWalletDatabase());
    wallet.SetWalletFlag(WALLET_FLAG_DESCRIPTORS);

    CExtKey master;
    std::vector<unsigned char> seed(32, 0x42);
    master.SetSeed(MakeByteSpan(seed));
    const std::string xpub = EncodeExtPubKey(master.Neuter());

    // 1. Top-level pkh(...) descriptor: raw P2PK coinstake output must be mine,
    //    solvable, retire keypool index, and appear in BIP158 filter scripts,
    //    while GetScriptPubKeys() stays exact for migratewallet.
    {
        FlatSigningProvider parse_keys;
        std::string err;
        auto desc = Parse("pkh(" + xpub + "/0/*)", parse_keys, err, /*require_checksum=*/false);
        BOOST_REQUIRE(desc != nullptr);
        WalletDescriptor wdesc(std::move(desc), /*creation_time=*/0, /*range_start=*/0, /*range_end=*/0, /*next_index=*/0);
        DescriptorScriptPubKeyMan spkm(wallet, wdesc, /*keypool_size=*/5);
        spkm.AddDescriptorKey(master.key, master.key.GetPubKey());
        BOOST_REQUIRE(spkm.TopUp(5));

        CExtKey child0;
        BOOST_REQUIRE(master.Derive(child0, 0));
        CExtKey leaf0;
        BOOST_REQUIRE(child0.Derive(leaf0, 0));
        const CPubKey pk0 = leaf0.key.GetPubKey();
        const CScript p2pkh = GetScriptForDestination(PKHash(pk0));
        const CScript p2pk = GetScriptForRawPubKey(pk0);

        SignatureData sigdata;
        BOOST_CHECK_EQUAL(spkm.IsMine(p2pkh), ISMINE_SPENDABLE);
        BOOST_CHECK_EQUAL(spkm.IsMine(p2pk), ISMINE_SPENDABLE);
        BOOST_CHECK(spkm.CanProvide(p2pk, sigdata));
        BOOST_CHECK(spkm.GetSolvingProvider(p2pk) != nullptr);

        // Exact inventory excludes P2PK; filter inventory includes it.
        const auto exact_spks = spkm.GetScriptPubKeys();
        const auto filter_spks = spkm.GetFilterScriptPubKeys(0);
        BOOST_CHECK_EQUAL(exact_spks.count(p2pkh), 1U);
        BOOST_CHECK_EQUAL(exact_spks.count(p2pk), 0U);
        BOOST_CHECK_EQUAL(filter_spks.count(p2pk), 1U);

        // Seeing P2PK first must advance next_index (retiring key 0 and topping up range_end).
        const int32_t before_end = spkm.GetEndRange();
        const auto marked = spkm.MarkUnusedAddresses(p2pk);
        BOOST_CHECK_EQUAL(marked.size(), 1U);
        BOOST_CHECK_EQUAL(spkm.GetEndRange(), before_end + 1);
    }

    // 2. sh(pkh(...)) descriptor: must NOT leak bare P2PK into exact or filter sets.
    {
        FlatSigningProvider parse_keys;
        std::string err;
        auto desc = Parse("sh(pkh(" + xpub + "/1/*))", parse_keys, err, /*require_checksum=*/false);
        BOOST_REQUIRE(desc != nullptr);
        WalletDescriptor wdesc(std::move(desc), 0, 0, 0, 0);
        DescriptorScriptPubKeyMan spkm(wallet, wdesc, /*keypool_size=*/3);
        spkm.AddDescriptorKey(master.key, master.key.GetPubKey());
        BOOST_REQUIRE(spkm.TopUp(3));

        CExtKey child1;
        BOOST_REQUIRE(master.Derive(child1, 1));
        CExtKey leaf0;
        BOOST_REQUIRE(child1.Derive(leaf0, 0));
        const CScript p2pk = GetScriptForRawPubKey(leaf0.key.GetPubKey());

        BOOST_CHECK_EQUAL(spkm.IsMine(p2pk), ISMINE_NO);
        BOOST_CHECK_EQUAL(spkm.GetScriptPubKeys().count(p2pk), 0U);
        BOOST_CHECK_EQUAL(spkm.GetFilterScriptPubKeys(0).count(p2pk), 0U);
    }
}

BOOST_AUTO_TEST_SUITE_END()
} // namespace wallet
