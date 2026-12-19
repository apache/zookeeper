/**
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

import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertTrue;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.PrintStream;
import java.nio.charset.StandardCharsets;
import java.util.Collections;
import org.apache.zookeeper.server.persistence.FileSnap;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;
import org.junit.jupiter.api.parallel.ResourceLock;
import org.junit.jupiter.api.parallel.Resources;

@ResourceLock(Resources.SYSTEM_OUT)
class SnapshotComparerTest {

    @TempDir
    File directory;

    @Test
    void ignoresSessionNodesAndTheirContributionToParentTotals() throws Exception {
        DataTree left = new DataTree();
        DataTree right = new DataTree();
        left.createNode("/app", new byte[3], null, 0, -1, 1, 1);
        right.createNode("/app", new byte[3], null, 0, -1, 1, 1);
        right.createNode("/app/session", new byte[100], null, 123, -1, 2, 2);
        right.createNode("/app/permanent", new byte[7], null, 0, -1, 3, 3);

        String output = compare(left, right);
        assertFalse(output.contains("/app/session"), output);
        assertTrue(output.contains("Node /app/permanent found only in right tree"), output);
        assertTrue(output.contains("Node /app found in both trees. Delta: 7 bytes, 1 descendants"), output);
    }

    @Test
    void changingOnlySessionDataProducesNoDifferences() throws Exception {
        DataTree left = new DataTree();
        DataTree right = new DataTree();
        left.createNode("/worker", new byte[3], null, 42, -1, 1, 1);
        right.createNode("/worker", new byte[9], null, 42, -1, 1, 1);
        String output = compare(left, right);
        assertFalse(output.contains("/worker"), output);
        assertFalse(output.contains("Delta:"), output);
    }

    @Test
    @ResourceLock(Resources.SYSTEM_PROPERTIES)
    void comparesContainersAndTtlNodes() throws Exception {
        String key = EphemeralType.EXTENDED_TYPES_ENABLED_PROPERTY;
        String previous = System.setProperty(key, "true");
        try {
            DataTree right = new DataTree();
            right.createNode("/container", new byte[2], null, EphemeralType.CONTAINER_EPHEMERAL_OWNER, -1, 1, 1);
            right.createNode("/ttl", new byte[3], null, EphemeralType.TTL.toEphemeralOwner(1000), -1, 2, 2);
            String output = compare(new DataTree(), right);
            assertTrue(output.contains("Node /container found only in right tree"), output);
            assertTrue(output.contains("Node /ttl found only in right tree"), output);
        } finally {
            if (previous == null) {
                System.clearProperty(key);
            } else {
                System.setProperty(key, previous);
            }
        }
    }

    private String compare(DataTree left, DataTree right) throws Exception {
        File first = new File(directory, "snapshot.1");
        File second = new File(directory, "snapshot.2");
        try (FileSnap snapshots = new FileSnap(directory)) {
            snapshots.serialize(left, Collections.emptyMap(), first, false);
            snapshots.serialize(right, Collections.emptyMap(), second, false);
        }
        PrintStream original = System.out;
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        try (PrintStream capture = new PrintStream(bytes, true, StandardCharsets.UTF_8.name())) {
            System.setOut(capture);
            SnapshotComparer.main(new String[]{"-l", first.getPath(), "-r", second.getPath(), "-b", "0", "-n", "0"});
        } finally {
            System.setOut(original);
        }
        return bytes.toString(StandardCharsets.UTF_8.name());
    }

}
