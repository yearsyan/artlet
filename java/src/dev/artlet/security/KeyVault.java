package dev.artlet.security;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.io.NotSerializableException;
import java.io.ObjectOutputStream;
import java.security.GeneralSecurityException;
import java.security.InvalidKeyException;
import java.security.Key;
import java.security.KeyFactory;
import java.security.KeyStoreException;
import java.security.PrivateKey;
import java.security.ProviderException;
import java.security.cert.Certificate;
import java.security.cert.CertificateFactory;
import java.security.spec.PKCS8EncodedKeySpec;
import java.util.Arrays;
import java.util.Collections;
import java.util.Enumeration;
import java.util.LinkedHashMap;
import java.util.Map;

import javax.crypto.SecretKey;
import javax.crypto.spec.SecretKeySpec;

/** One registry shared by all KeyStore instances in the current APK process. */
final class KeyVault {
    private static Map<String, Entry> keys;

    // No encoded bytes or references to the provider key in application-visible handles.
    private abstract static class Handle implements Key {
        final String alias;
        private final String algorithm;

        Handle(String alias, String algorithm) {
            this.alias = alias;
            this.algorithm = algorithm;
        }
        @Override public String getAlgorithm() { return algorithm; }
        @Override public String getFormat() { return null; }
        @Override public byte[] getEncoded() { return null; }
        private void writeObject(ObjectOutputStream out) throws IOException {
            throw new NotSerializableException("AndroidKeyStore handle");
        }
    }

    static final class Secret extends Handle implements SecretKey {
        Secret(String alias, String algorithm) { super(alias, algorithm); }
    }
    static final class Asymmetric extends Handle implements PrivateKey {
        Asymmetric(String alias, String algorithm) { super(alias, algorithm); }
    }

    static final class Entry {
        final Policy policy;
        final Key material;
        final Certificate certificate;
        final Key handle;

        Entry(Policy policy, Key material, Certificate certificate) {
            this.policy = policy;
            this.material = material;
            this.certificate = certificate;
            handle = certificate == null ? new Secret(policy.alias, policy.algorithm)
                    : new Asymmetric(policy.alias, policy.algorithm);
        }

        void save(DataOutputStream out) throws IOException, GeneralSecurityException {
            policy.save(out);
            byte[] raw = material.getEncoded();
            try {
                out.writeInt(raw.length);
                out.write(raw);
            } finally {
                Arrays.fill(raw, (byte) 0);
            }
            byte[] der = certificate == null ? new byte[0] : certificate.getEncoded();
            out.writeInt(der.length);
            out.write(der);
        }

        static Entry read(DataInputStream in) throws IOException, GeneralSecurityException {
            Policy policy = new Policy(in);
            byte[] raw = readBytes(in);
            try {
                byte[] der = readBytes(in);
                if (der.length == 0) return new Entry(policy, new SecretKeySpec(raw, policy.algorithm), null);
                Key key = KeyFactory.getInstance(policy.algorithm).generatePrivate(new PKCS8EncodedKeySpec(raw));
                Certificate cert = CertificateFactory.getInstance("X.509")
                        .generateCertificate(new ByteArrayInputStream(der));
                return new Entry(policy, key, cert);
            } finally {
                Arrays.fill(raw, (byte) 0);
            }
        }

        private static byte[] readBytes(DataInputStream in) throws IOException {
            int length = in.readInt();
            if (length < 0 || length > in.available()) throw new IOException("Invalid keystore record");
            byte[] data = new byte[length];
            in.readFully(data);
            return data;
        }
    }

    static synchronized void load() throws IOException {
        if (keys != null) return;
        Map<String, Entry> loaded = new LinkedHashMap<>();
        try {
            byte[] clear = AppSecrets.get().read(AppSecrets.Store.KEYS);
            if (clear != null) {
                try {
                    DataInputStream input = new DataInputStream(new ByteArrayInputStream(clear));
                    while (input.available() > 0) {
                        Entry entry = Entry.read(input);
                        loaded.put(entry.policy.alias, entry);
                    }
                } finally {
                    Arrays.fill(clear, (byte) 0);
                }
            }
            keys = loaded;
        } catch (GeneralSecurityException | RuntimeException failure) {
            throw new IOException("Cannot open AndroidKeyStore", failure);
        }
    }

    static synchronized Entry find(String alias) { return keys.get(alias); }
    static synchronized int size() { return keys.size(); }
    static synchronized Enumeration<String> aliases() {
        return Collections.enumeration(new java.util.ArrayList<>(keys.keySet()));
    }

    static synchronized Entry unwrap(Key key) throws InvalidKeyException {
        if (!(key instanceof Handle)) throw new InvalidKeyException("Expected AndroidKeyStore key");
        Entry entry = keys.get(((Handle) key).alias);
        if (entry == null || entry.handle != key) throw new InvalidKeyException("Key deleted or replaced");
        return entry;
    }

    static synchronized Key put(Entry entry) {
        try {
            load();
            commit(entry.policy.alias, entry);
            return entry.handle;
        } catch (IOException | GeneralSecurityException failure) {
            throw new ProviderException("Cannot persist AndroidKeyStore entry", failure);
        }
    }

    static synchronized void delete(String alias) throws KeyStoreException {
        if (!keys.containsKey(alias)) return;
        try {
            commit(alias, null);
        } catch (IOException | GeneralSecurityException failure) {
            throw new KeyStoreException("Cannot delete AndroidKeyStore entry", failure);
        }
    }

    private static void commit(String alias, Entry replacement) throws IOException, GeneralSecurityException {
        Map<String, Entry> updated = new LinkedHashMap<>(keys);
        if (replacement == null) updated.remove(alias);
        else updated.put(alias, replacement);
        ByteArrayOutputStream buffer = new ByteArrayOutputStream();
        DataOutputStream out = new DataOutputStream(buffer);
        for (Entry entry : updated.values()) entry.save(out);
        byte[] clear = updated.isEmpty() ? null : buffer.toByteArray();
        try {
            AppSecrets.get().write(AppSecrets.Store.KEYS, clear);
            keys = updated;
        } finally {
            if (clear != null) Arrays.fill(clear, (byte) 0);
        }
    }
}
