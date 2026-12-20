package dev.artlet.webview;

import android.net.Uri;

import java.net.Inet6Address;
import java.net.InetAddress;
import java.net.URI;
import java.net.UnknownHostException;
import java.util.Locale;

/** Canonicalize AndroidX rules before sending them to the renderer. No DNS lookups. */
final class MessageOrigins {
    private MessageOrigins() {}

    static String[] rules(String[] input) {
        String[] result = new String[input.length];
        for (int i = 0; i < input.length; i++) {
            String rule = input[i].toLowerCase(Locale.ROOT);
            if (rule.equals("*") || rule.matches("[a-z][a-z0-9+.-]*://")
                    && !rule.equals("http://") && !rule.equals("https://")) {
                result[i] = rule;
            } else {
                boolean wildcard = rule.startsWith("https://*.") || rule.startsWith("http://*.");
                URI uri = URI.create(wildcard ? rule.replaceFirst("\\*\\.", "") : rule);
                if (!("https".equals(uri.getScheme()) || "http".equals(uri.getScheme()))
                        || !"".equals(uri.getRawPath()) || uri.getRawQuery() != null
                        || uri.getRawFragment() != null || uri.getRawUserInfo() != null
                        || rule.endsWith(":") || (wildcard && (rule.contains("[")
                        || uri.getHost() != null && uri.getHost().matches("[0-9.]+")))) {
                    throw new IllegalArgumentException("Invalid WebMessage origin rule");
                }
                result[i] = canonical(uri, wildcard);
            }
        }
        return result;
    }

    static String target(Uri target) {
        String raw = target.toString();
        if (raw.isEmpty() || raw.equals("*")) return "*";
        return canonical(URI.create(raw), false);
    }

    static boolean matches(String[] rules, String origin) {
        for (String rule : rules) {
            if (rule.equals("*") || rule.equals(origin)) return true;
            if (rule.endsWith("://") && origin.startsWith(rule)) return true;
            int star = rule.indexOf("*.");
            if (star >= 0 && origin.startsWith(rule.substring(0, star))
                    && origin.endsWith(rule.substring(star + 1)) && origin.length() >= rule.length()) {
                return true;
            }
        }
        return false;
    }

    private static String canonical(URI uri, boolean wildcard) {
        String host = uri.getHost();
        int port = uri.getPort();
        if (host == null || uri.getScheme() == null || port > 65535
                || uri.getRawUserInfo() != null || host.contains("%")) {
            throw new IllegalArgumentException("Invalid WebMessage origin");
        }
        String scheme = uri.getScheme().toLowerCase(Locale.ROOT);
        if (host.startsWith("[")) host = ipv6(host);
        if (("http".equals(scheme) && port == 80) || ("https".equals(scheme) && port == 443)) port = -1;
        return scheme + "://" + (wildcard ? "*." : "") + host.toLowerCase(Locale.ROOT)
                + (port < 0 ? "" : ":" + port);
    }

    private static String ipv6(String host) {
        // URI has already validated the bracketed IPv6 literal. Match Chromium's
        // serialization (longest zero run, leftmost on ties).
        try {
            InetAddress address = InetAddress.getByName(host);
            if (!(address instanceof Inet6Address)) throw new IllegalArgumentException("Invalid IPv6");
            byte[] bytes = address.getAddress();
            String[] words = new String[8];
            int start = -1, count = 1, run = 0;
            for (int i = 0; i < 8; i++) {
                int word = (bytes[2 * i] & 255) << 8 | (bytes[2 * i + 1] & 255);
                words[i] = Integer.toHexString(word);
                run = word == 0 ? run + 1 : 0;
                if (run > count) {
                    count = run;
                    start = i + 1 - run;
                }
            }
            if (start < 0) return "[" + String.join(":", words) + "]";
            return "[" + String.join(":", java.util.Arrays.copyOfRange(words, 0, start)) + "::"
                    + String.join(":", java.util.Arrays.copyOfRange(words, start + count, 8)) + "]";
        } catch (UnknownHostException invalid) {
            throw new IllegalArgumentException("Invalid IPv6", invalid);
        }
    }
}
