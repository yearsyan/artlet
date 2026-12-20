// SPDX-License-Identifier: Apache-2.0
import java.io.InputStream;
import java.util.TimeZone;

/** Check VMClassLoader access to resources from multiple boot JARs after moving the pack. */
public final class BootImageProbe {
    public static void main(String[] args) throws Exception {
        for (String path : new String[] {
                "/calendars.properties",
                "/android/icu/ICUConfig.properties",
                "/org/apache/xml/serializer/Encodings.properties"}) {
            try (InputStream stream = Object.class.getResourceAsStream(path)) {
                if (stream == null || stream.read() == -1) {
                    throw new AssertionError("Missing boot resource " + path);
                }
            }
        }
        // ZoneInfoDb silently falls back to a GMT-only database on a missing APEX.
        TimeZone zone = TimeZone.getTimeZone("Asia/Shanghai");
        if (!"Asia/Shanghai".equals(zone.getID()) || zone.getRawOffset() != 8 * 60 * 60 * 1000) {
            throw new AssertionError("Missing time zone data in relocated runtime");
        }
        System.out.println("BOOT_RESOURCES_PASS");
    }
}
