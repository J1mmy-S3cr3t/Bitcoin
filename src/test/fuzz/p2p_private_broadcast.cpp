// Copyright (c) The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <banman.h>
#include <net.h>
#include <net_processing.h>
#include <protocol.h>
#include <sync.h>
#include <test/fuzz/FuzzedDataProvider.h>
#include <test/fuzz/fuzz.h>
#include <test/fuzz/util.h>
#include <test/fuzz/util/net.h>
#include <test/util/net.h>
#include <test/util/setup_common.h>
#include <test/util/time.h>
#include <test/util/validation.h>
#include <util/time.h>
#include <validationinterface.h>

#include <array>
#include <ios>
#include <memory>

namespace {
TestingSetup* g_setup;

void initialize()
{
    static const auto testing_setup = MakeNoLogFileContext<TestingSetup>(
        /*chain_type=*/ChainType::REGTEST);
    g_setup = testing_setup.get();
}

// Outbound message types permitted on private broadcast connections.
// CConnman::PushMessage silently drops all others.
constexpr std::array OUTBOUND_MSG_TYPES{
    NetMsgType::VERSION,
    NetMsgType::VERACK,
    NetMsgType::INV,
    NetMsgType::TX,
    NetMsgType::PING,
};
} // namespace

FUZZ_TARGET(p2p_private_broadcast, .init = ::initialize)
{
    SeedRandomStateForTest(SeedRand::ZEROS);
    FuzzedDataProvider fuzzed_data_provider(buffer.data(), buffer.size());

    auto& node{g_setup->m_node};
    auto& connman{static_cast<ConnmanTestMsg&>(*node.connman)};
    auto& chainman{static_cast<TestChainstateManager&>(*node.chainman)};

    NodeClockContext clock_ctx{1610000000s};
    chainman.ResetIbd();

    // Reset, so that dangling pointers can be detected by sanitizers.
    node.banman.reset();
    node.addrman.reset();
    node.peerman.reset();
    node.addrman = std::make_unique<AddrMan>(
        *node.netgroupman, /*deterministic=*/true, /*consistency_check_ratio=*/0);
    node.peerman = PeerManager::make(connman, *node.addrman,
                                     /*banman=*/nullptr, chainman,
                                     *node.mempool, *node.warnings,
                                     PeerManager::Options{
                                         .reconcile_txs = true,
                                         .deterministic_rng = true,
                                     });
    connman.SetMsgProc(node.peerman.get());
    connman.SetAddrman(*node.addrman);

    // Seed m_tx_for_private_broadcast so PushPrivateBroadcastTx has a
    // transaction to send after the handshake completes.
    node.peerman->InitiateTxBroadcastPrivate(
        MakeTransactionRef(ConsumeTransaction(fuzzed_data_provider, /*prevout_txids=*/std::nullopt)));

    LOCK(NetEventsInterface::g_msgproc_mutex);

    static NodeId node_id{0};
    auto pb_node = std::make_unique<CNode>(
        /*id=*/node_id++,
        /*sock=*/std::make_shared<FuzzedSock>(fuzzed_data_provider),
        /*addrIn=*/ConsumeAddress(fuzzed_data_provider),
        /*nKeyedNetGroupIn=*/fuzzed_data_provider.ConsumeIntegral<uint64_t>(),
        /*nLocalHostNonceIn=*/fuzzed_data_provider.ConsumeIntegral<uint64_t>(),
        /*addrBindIn=*/ConsumeAddress(fuzzed_data_provider),
        /*addrNameIn=*/fuzzed_data_provider.ConsumeRandomLengthString(64),
        /*conn_type_in=*/ConnectionType::PRIVATE_BROADCAST,
        /*inbound_onion=*/false,
        /*network_key=*/fuzzed_data_provider.ConsumeIntegral<uint64_t>());

    connman.AddTestNode(*pb_node);
    node.peerman->InitializeNode(
        *pb_node,
        NODE_NONE); // We advertise our services as NODE_NONE to private broadcast peers (see PushNodeVersion()).

    CNode& p2p_node = *pb_node.release();

    LIMITED_WHILE(!p2p_node.fDisconnect && fuzzed_data_provider.ConsumeBool(), 100)
    {
        clock_ctx += std::chrono::seconds{
            fuzzed_data_provider.ConsumeIntegralInRange<int64_t>(0, 600)};

        CSerializedNetMsg net_msg;
        net_msg.m_type = PickValue(fuzzed_data_provider, OUTBOUND_MSG_TYPES);
        net_msg.data = ConsumeRandomLengthByteVector(fuzzed_data_provider, MAX_PROTOCOL_MESSAGE_LENGTH);

        connman.FlushSendBuffer(p2p_node);
        (void)connman.ReceiveMsgFrom(p2p_node, std::move(net_msg));

        bool more_work{true};
        while (more_work) {
            p2p_node.fPauseSend = false;
            try {
                more_work = connman.ProcessMessagesOnce(p2p_node);
            } catch (const std::ios_base::failure&) {
            }
            node.peerman->SendMessages(p2p_node);
        }
    }
    node.connman->StopNodes();
}
