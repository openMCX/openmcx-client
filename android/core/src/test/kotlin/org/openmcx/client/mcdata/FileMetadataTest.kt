//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcdata

import org.junit.Assert.*
import org.junit.Test

class FileMetadataTest {
    @Test fun metadataPreservesNameSizeHashAndAvailability() {
        val hash = "a".repeat(64)
        val fixture = "file-selector:name:\"résumé.pdf\" type:application/pdf size:100000000 hash:sha-256:" +
            "AA:".repeat(31) + "AA\r\nfile-availability:Mon, 21 Sep 2026 14:13:20 +0000"
        val metadata = FileMetadata("résumé.pdf", "application/pdf", 100_000_000, hash, 1_790_000_000)
        assertEquals(fixture, metadata.encode())
        assertEquals(metadata, FileMetadata.parse(fixture))
    }

    @Test fun optionalHashAndAvailabilityRemainAbsent() {
        val value = FileMetadata.parse("file-selector:name:\"clip.mp4\" type:video/mp4 size:42")
        assertEquals(42L, value.size)
        assertNull(value.sha256)
        assertNull(value.availableUntil)
    }

    @Test fun rejectsMalformedAndInjectedMetadata() {
        for (size in listOf("-1", "9223372036854775808", "foo")) {
            assertThrows(McdataCodecError::class.java) { FileMetadata.parse("file-selector:name:\"x\" type:text/plain size:$size") }
        }
        assertThrows(McdataCodecError::class.java) { FileMetadata.parse("file-selector:name:\"x\" type:text/plain size:1 hash:sha-256:AA") }
        assertThrows(IllegalArgumentException::class.java) { FileMetadata("a\r\nInjected: x", "text/plain", 1, null, null).encode() }
    }

    /** TS 24.282 §15.2.17: file-selector, file-date (RFC 5547), file-availability and file-description, one per line. */
    @Test fun dateAvailabilityAndDescription() {
        val metadata = FileMetadata("a.pdf", "application/pdf", 10, null, 1_790_000_000, 1_790_000_000, "the plan")
        val text = "file-selector:name:\"a.pdf\" type:application/pdf size:10\r\n" +
            "file-date:modification:\"Mon, 21 Sep 2026 14:13:20 +0000\"\r\n" +
            "file-availability:Mon, 21 Sep 2026 14:13:20 +0000\r\nfile-description:the plan"
        assertEquals(text, metadata.encode())
        assertEquals(metadata, FileMetadata.parse(text))
        assertNull(FileMetadata.parse("file-selector:name:\"x\" size:1\r\nfile-date:creation:\"Mon, 21 Sep 2026 14:13:20 +0000\"").modified)
        // A description cannot add a line.
        assertEquals(4, metadata.copy(description = "a\r\nfile-selector:x").encode().split("\r\n").size)
    }
}
