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

import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.Mockito.CALLS_REAL_METHODS;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.mockConstruction;
import static org.mockito.Mockito.verify;
import java.io.IOException;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.SocketAddress;
import java.util.Optional;
import org.junit.jupiter.api.Test;
import org.mockito.MockedConstruction;

public class LeaderTest {

    /*
     * ZOOKEEPER-5145: when binding the leader election address fails, the
     * ServerSocket allocated in createServerSocket() used to be left to the
     * garbage collector. It must be closed on the failure path.
     */
    @Test
    public void testCreateServerSocketClosesSocketWhenBindFails() throws Exception {
        Leader leader = mock(Leader.class, CALLS_REAL_METHODS);
        InetSocketAddress address = new InetSocketAddress("127.0.0.1", 0);

        try (MockedConstruction<ServerSocket> mocked = mockConstruction(
                ServerSocket.class,
                (mockSocket, context) -> doThrow(new IOException("bind failed"))
                        .when(mockSocket).bind(any(SocketAddress.class)))) {

            Optional<ServerSocket> serverSocket = leader.createServerSocket(address, false, false);

            assertFalse(serverSocket.isPresent(), "createServerSocket should return empty when bind fails");
            verify(mocked.constructed().get(0)).close();
        }
    }
}
