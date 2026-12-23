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

package org.apache.zookeeper.server;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertNull;
import org.apache.zookeeper.ZKTestCase;
import org.apache.zookeeper.data.Stat;
import org.junit.jupiter.api.Test;

public class ResponseCacheSizeTest extends ZKTestCase {

    @Test
    public void testResponseCacheHoldsConfiguredNumberOfEntries() {
        ResponseCache cache = new ResponseCache(4, "test");
        Stat stat = new Stat();
        for (int i = 0; i < 4; i++) {
            cache.put("/node" + i, new byte[]{(byte) i}, stat);
        }
        for (int i = 0; i < 4; i++) {
            assertArrayEquals(new byte[]{(byte) i}, cache.get("/node" + i, stat));
        }

        cache.put("/node4", new byte[]{4}, stat);
        assertNull(cache.get("/node0", stat));
        assertArrayEquals(new byte[]{4}, cache.get("/node4", stat));
    }

}
