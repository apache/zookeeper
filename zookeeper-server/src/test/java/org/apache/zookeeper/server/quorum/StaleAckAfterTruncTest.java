/*
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

package org.apache.zookeeper.server.quorum;

import static org.apache.zookeeper.test.ClientBase.CONNECTION_TIMEOUT;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assertions.fail;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import javax.security.sasl.SaslException;
import org.apache.zookeeper.CreateMode;
import org.apache.zookeeper.PortAssignment;
import org.apache.zookeeper.ZooDefs.Ids;
import org.apache.zookeeper.ZooKeeper;
import org.apache.zookeeper.data.Stat;
import org.apache.zookeeper.server.persistence.FileTxnSnapLog;
import org.apache.zookeeper.server.quorum.Leader.Proposal;
import org.apache.zookeeper.server.util.ZxidUtils;
import org.apache.zookeeper.test.ClientBase;
import org.apache.zookeeper.test.ClientBase.CountdownWatcher;
import org.junit.jupiter.api.AfterEach;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.Timeout;

/**
 * A follower that ACKed an outstanding proposal and then truncated it during a
 * re-sync still counts towards that proposal's quorum, because the ACK set of an
 * outstanding proposal only ever grows. The leader can therefore commit, and
 * acknowledge to the client, a write that only a minority actually holds. If the
 * leader then fails before the remaining followers learn the proposal, the next
 * epoch is formed by servers that never had it and the acknowledged write is lost.
 *
 * Roles (assigned relative to the elected leader):
 *   L  - epoch-1 leader
 *   e  - ACKs p, then restarts and is told to TRUNC p away
 *   d  - receives the PROPOSAL for p late and ACKs it, completing the "quorum"
 *   x1, x2 - never see p; together with e they form the next epoch's quorum
 */
public class StaleAckAfterTruncTest extends QuorumPeerTestBase {

    private static final int SERVER_COUNT = 5;

    private final MainThread[] mt = new MainThread[SERVER_COUNT];
    private final int[] clientPorts = new int[SERVER_COUNT];

    /** Per-server injection state, keyed by myid so that it survives a restart. */
    private static final Map<Long, Ctl> CTL = new ConcurrentHashMap<>();

    private static class Ctl {
        /** Hold PROPOSAL/COMMIT packets of this epoch instead of processing them. */
        volatile long holdEpoch = -1;
        final List<QuorumPacket> held = Collections.synchronizedList(new ArrayList<>());
        volatile boolean releaseHeld;
        /** Stop reading sync packets right after TRUNC has been applied. */
        volatile boolean stallAfterTrunc;
        volatile boolean sawTrunc;
        final CountDownLatch truncApplied = new CountDownLatch(1);
        final CountDownLatch unstall = new CountDownLatch(1);
    }

    @Test
    @Timeout(value = 180)
    public void testAckOfTruncatedProposalDoesNotCount() throws Exception {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < SERVER_COUNT; i++) {
            clientPorts[i] = PortAssignment.unique();
            sb.append("server.").append(i).append("=127.0.0.1:").append(PortAssignment.unique())
              .append(":").append(PortAssignment.unique()).append(":participant;127.0.0.1:")
              .append(clientPorts[i]).append("\n");
        }
        String quorumCfg = sb.toString();

        for (int i = 0; i < SERVER_COUNT; i++) {
            CTL.put((long) i, new Ctl());
            startServer(i, quorumCfg);
        }
        for (int i = 0; i < SERVER_COUNT; i++) {
            assertTrue(ClientBase.waitForServerUp("127.0.0.1:" + clientPorts[i], CONNECTION_TIMEOUT),
                    "waiting for server " + i + " being up");
        }

        int leader = findLeader();
        assertTrue(leader >= 0, "no leader elected");

        // Pick the roles among the four followers.
        List<Integer> followers = new ArrayList<>();
        for (int i = 0; i < SERVER_COUNT; i++) {
            if (i != leader) {
                followers.add(i);
            }
        }
        int e = followers.get(0);
        int d = followers.get(1);
        int x1 = followers.get(2);
        int x2 = followers.get(3);

        CountdownWatcher watch = new CountdownWatcher();
        ZooKeeper zk = new ZooKeeper("127.0.0.1:" + clientPorts[leader], CONNECTION_TIMEOUT, watch);
        watch.waitForConnected(CONNECTION_TIMEOUT);

        zk.create("/warmup", new byte[0], Ids.OPEN_ACL_UNSAFE, CreateMode.PERSISTENT);
        Stat warm = zk.exists("/warmup", false);
        assertNotNull(warm, "/warmup should exist");
        long epoch = ZxidUtils.getEpochFromZxid(warm.getMzxid());

        // Network delay: everyone except e is slow to receive the next proposal.
        CTL.get((long) d).holdEpoch = epoch;
        CTL.get((long) x1).holdEpoch = epoch;
        CTL.get((long) x2).holdEpoch = epoch;

        CompletableFuture<Integer> createRc = new CompletableFuture<>();
        zk.create("/p", "p".getBytes(), Ids.OPEN_ACL_UNSAFE, CreateMode.PERSISTENT,
            (rc, path, ctx, name) -> createRc.complete(rc), null);

        // e logs p and ACKs it. The ACK set is {leader, e}, not a quorum of five.
        Leader ld = mt[leader].main.quorumPeer.leader;
        waitFor("e's ACK of p to reach the leader", () -> {
            synchronized (ld) {
                return outstandingWithAck(ld, e) != null;
            }
        }, 30);
        Map.Entry<Long, Proposal> pEntry = outstandingWithAck(ld, e);
        long pZxid = pEntry.getKey();
        Proposal p = pEntry.getValue();
        assertEquals(2, ackSetSize(p), "p should be ACKed by exactly the leader and e: " + p.ackSetsToString());

        // e restarts while p is still outstanding. It reports p as its last logged
        // zxid, the leader has not committed p, so syncFollower sends TRUNC and e
        // drops p from its log. The leader's ACK set for p is left untouched.
        Ctl ce = CTL.get((long) e);
        ce.stallAfterTrunc = true;
        mt[e].shutdown();
        restartServer(e);
        assertTrue(ce.truncApplied.await(60, TimeUnit.SECONDS), "e never applied TRUNC");
        // On current code e's ACK is still in the set even though e no longer holds p.
        LOG.info("after e truncated p, the leader's ACK set for p is {} (e still counted: {})",
                p.ackSetsToString(), ackSetContains(p, e));

        // d finally receives the PROPOSAL and ACKs it. On buggy code the leader
        // accepts {leader, d, e} as a quorum and commits, even though only the
        // leader and d actually hold p. On fixed code e's ACK has been revoked,
        // so {leader, d} is not a quorum and p stays outstanding.
        CTL.get((long) d).holdEpoch = -1;
        CTL.get((long) d).releaseHeld = true;

        // processAck runs under the Leader monitor, so once d's ACK is visible
        // under that monitor the commit decision for it has already been made.
        waitFor("d's ACK of p to reach the leader", () -> {
            synchronized (ld) {
                return ackSetContains(p, d);
            }
        }, 30);
        boolean committed;
        synchronized (ld) {
            committed = !ld.outstandingProposals.containsKey(pZxid);
        }
        if (!committed) {
            LOG.info("leader correctly withheld p; ack set is {}", p.ackSetsToString());
            assertFalse(createRc.isDone(), "the client must not be told that an uncommitted write succeeded");
            return;
        }
        assertEquals(0, (int) createRc.get(30, TimeUnit.SECONDS),
                "the leader committed p, so the client should be told the create succeeded");

        // The leader fails before x1 and x2 learn p, and d is unavailable too.
        mt[leader].shutdown();
        mt[d].shutdown();
        ce.unstall.countDown();
        zk.close();

        // x1, x2 and e form the next epoch. None of them holds p.
        int newLeader = waitForNewLeader(leader);
        assertTrue(newLeader == e || newLeader == x1 || newLeader == x2,
                "unexpected new leader " + newLeader);

        watch = new CountdownWatcher();
        zk = new ZooKeeper("127.0.0.1:" + clientPorts[newLeader], CONNECTION_TIMEOUT, watch);
        watch.waitForConnected(CONNECTION_TIMEOUT);
        zk.create("/q", "q".getBytes(), Ids.OPEN_ACL_UNSAFE, CreateMode.PERSISTENT);

        Stat lost = zk.exists("/p", false);
        zk.close();
        assertNotNull(lost, "Committed write /p is lost: the client was told the create succeeded, "
                + "but /p is not present on the new leader. The leader committed p using an ACK from a "
                + "follower that had already truncated p during its re-sync.");
    }

    private void startServer(int i, String quorumCfg) throws Exception {
        mt[i] = new MainThread(i, clientPorts[i], quorumCfg, false) {
            @Override
            public TestQPMain getTestQPMain() {
                return new MockTestQPMain(i);
            }
        };
        awaitStart(i);
    }

    /** Restarts in place: a new MainThread would get a fresh, empty data directory. */
    private void restartServer(int i) throws Exception {
        awaitStart(i);
    }

    private void awaitStart(int i) throws Exception {
        mt[i].start();
        int waited = 0;
        while (mt[i].getQuorumPeer() == null) {
            if (++waited > 300) {
                fail("server " + i + " did not start");
            }
            Thread.sleep(100);
        }
    }

    private static int ackSetSize(Proposal p) {
        int n = 0;
        for (SyncedLearnerTracker.QuorumVerifierAcksetPair pair : p.qvAcksetPairs) {
            n = Math.max(n, pair.getAckset().size());
        }
        return n;
    }

    private static boolean ackSetContains(Proposal p, long sid) {
        for (SyncedLearnerTracker.QuorumVerifierAcksetPair pair : p.qvAcksetPairs) {
            if (pair.getAckset().contains(sid)) {
                return true;
            }
        }
        return false;
    }

    /** The outstandingProposals key is the proposal's zxid. */
    private static Map.Entry<Long, Proposal> outstandingWithAck(Leader ld, long sid) {
        for (Map.Entry<Long, Proposal> en : ld.outstandingProposals.entrySet()) {
            if (ackSetContains(en.getValue(), sid)) {
                return en;
            }
        }
        return null;
    }

    private int findLeader() throws Exception {
        for (int attempt = 0; attempt < 200; attempt++) {
            for (int i = 0; i < SERVER_COUNT; i++) {
                QuorumPeer q = mt[i].getQuorumPeer();
                if (q != null && q.leader != null) {
                    return i;
                }
            }
            Thread.sleep(100);
        }
        return -1;
    }

    private int waitForNewLeader(int oldLeader) throws Exception {
        for (int attempt = 0; attempt < 900; attempt++) {
            for (int i = 0; i < SERVER_COUNT; i++) {
                if (i == oldLeader) {
                    continue;
                }
                QuorumPeer q = mt[i].getQuorumPeer();
                if (q != null && q.leader != null
                        && q.getPeerState() == QuorumPeer.ServerState.LEADING
                        && ClientBase.waitForServerUp("127.0.0.1:" + clientPorts[i], 1000)) {
                    return i;
                }
            }
            Thread.sleep(100);
        }
        fail("no new leader was elected");
        return -1;
    }

    @AfterEach
    public void tearDown() {
        CTL.values().forEach(c -> c.unstall.countDown());
        for (MainThread t : mt) {
            if (t != null) {
                try {
                    t.shutdown();
                } catch (InterruptedException e) {
                    LOG.warn("interrupted while shutting down a peer", e);
                }
            }
        }
        CTL.clear();
    }

    static class CustomQuorumPeer extends QuorumPeer {

        private final long mySid;

        CustomQuorumPeer(long mySid) throws SaslException {
            this.mySid = mySid;
        }

        @Override
        protected Follower makeFollower(FileTxnSnapLog logFactory) throws IOException {
            final Ctl c = CTL.get(mySid);
            return new Follower(this, new FollowerZooKeeperServer(logFactory, this, this.getZkDb())) {

                @Override
                void readPacket(QuorumPacket pp) throws IOException {
                    if (c != null && c.stallAfterTrunc && c.sawTrunc) {
                        c.stallAfterTrunc = false;
                        c.sawTrunc = false;
                        c.truncApplied.countDown();
                        try {
                            c.unstall.await();
                        } catch (InterruptedException e) {
                            Thread.currentThread().interrupt();
                        }
                        throw new IOException("injected: follower stalled after applying TRUNC");
                    }
                    super.readPacket(pp);
                    if (c != null && pp.getType() == Leader.TRUNC) {
                        c.sawTrunc = true;
                    }
                }

                @Override
                protected void processPacket(QuorumPacket qp) throws Exception {
                    if (c == null) {
                        super.processPacket(qp);
                        return;
                    }
                    if (c.releaseHeld) {
                        c.releaseHeld = false;
                        List<QuorumPacket> pending;
                        synchronized (c.held) {
                            pending = new ArrayList<>(c.held);
                            c.held.clear();
                        }
                        for (QuorumPacket h : pending) {
                            super.processPacket(h);
                        }
                    }
                    int type = qp.getType();
                    if ((type == Leader.PROPOSAL || type == Leader.COMMIT)
                            && ZxidUtils.getEpochFromZxid(qp.getZxid()) == c.holdEpoch) {
                        c.held.add(new QuorumPacket(type, qp.getZxid(), qp.getData(), qp.getAuthinfo()));
                        return;
                    }
                    super.processPacket(qp);
                }
            };
        }
    }

    static class MockTestQPMain extends TestQPMain {

        private final long sid;

        MockTestQPMain(long sid) {
            this.sid = sid;
        }

        @Override
        protected QuorumPeer getQuorumPeer() throws SaslException {
            return new CustomQuorumPeer(sid);
        }
    }
}
