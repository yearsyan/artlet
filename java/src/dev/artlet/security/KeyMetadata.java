package dev.artlet.security;

import android.security.keystore.KeyInfo;
import android.security.keystore.KeyProperties;

import java.security.InvalidKeyException;
import java.security.Key;
import java.security.KeyFactorySpi;
import java.security.PrivateKey;
import java.security.PublicKey;
import java.security.spec.InvalidKeySpecException;
import java.security.spec.KeySpec;
import java.util.Date;

import javax.crypto.SecretKey;
import javax.crypto.SecretKeyFactorySpi;

/** The framework pack provides the platform KeyInfo constructor hidden from the public SDK. */
public final class KeyMetadata {
    private static Date date(long millis) { return millis == 0 ? null : new Date(millis); }

    private static Policy policy(Key key, String algorithm) throws InvalidKeyException {
        Policy p = KeyVault.unwrap(key).policy;
        if (!algorithm.equals(p.algorithm)) throw new InvalidKeyException("Key algorithm mismatch");
        return p;
    }

    private static KeyInfo info(Key key, String algorithm, Class<?> type) throws InvalidKeySpecException {
        if (type != KeyInfo.class) throw new InvalidKeySpecException("Only KeyInfo is available");
        try {
            Policy p = policy(key, algorithm);
            return KeyInfo.class.getConstructor(String.class, boolean.class, int.class, int.class,
                    Date.class, Date.class, Date.class, int.class, String[].class, String[].class,
                    String[].class, String[].class, boolean.class, int.class, int.class, boolean.class,
                    boolean.class, boolean.class, boolean.class, boolean.class, boolean.class,
                    int.class, int.class).newInstance(p.alias, false, KeyProperties.ORIGIN_GENERATED,
                    p.size, date(p.start), date(p.originateUntil), date(p.consumeUntil), p.purposes,
                    p.encryption.clone(), p.signatures.clone(), p.digests.clone(), p.modes.clone(),
                    false, -1, 0, false, false, false, false, false, false,
                    KeyProperties.SECURITY_LEVEL_SOFTWARE, KeyProperties.UNRESTRICTED_USAGE_COUNT);
        } catch (ReflectiveOperationException | InvalidKeyException failure) {
            throw new InvalidKeySpecException(failure);
        }
    }

    public static final class AES extends Symmetric { public AES() { super("AES"); } }
    public static final class HMAC extends Symmetric { public HMAC() { super("HmacSHA256"); } }
    public static final class RSA extends Asymmetric { public RSA() { super("RSA"); } }
    public static final class EC extends Asymmetric { public EC() { super("EC"); } }

    private abstract static class Symmetric extends SecretKeyFactorySpi {
        private final String algorithm;
        Symmetric(String algorithm) { this.algorithm = algorithm; }
        @Override protected KeySpec engineGetKeySpec(SecretKey key, Class<?> type)
                throws InvalidKeySpecException { return info(key, algorithm, type); }
        @Override protected SecretKey engineGenerateSecret(KeySpec spec) throws InvalidKeySpecException {
            throw new InvalidKeySpecException("Use KeyGenerator");
        }
        @Override protected SecretKey engineTranslateKey(SecretKey key) throws InvalidKeyException {
            policy(key, algorithm);
            return key;
        }
    }

    private abstract static class Asymmetric extends KeyFactorySpi {
        private final String algorithm;
        Asymmetric(String algorithm) { this.algorithm = algorithm; }
        @Override protected <T extends KeySpec> T engineGetKeySpec(Key key, Class<T> type)
                throws InvalidKeySpecException { return type.cast(info(key, algorithm, type)); }
        @Override protected PrivateKey engineGeneratePrivate(KeySpec spec) throws InvalidKeySpecException {
            throw new InvalidKeySpecException("Use KeyPairGenerator");
        }
        @Override protected PublicKey engineGeneratePublic(KeySpec spec) throws InvalidKeySpecException {
            throw new InvalidKeySpecException("Use the public key from the certificate");
        }
        @Override protected Key engineTranslateKey(Key key) throws InvalidKeyException {
            policy(key, algorithm);
            return key;
        }
    }
}
