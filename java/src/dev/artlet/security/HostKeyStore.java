package dev.artlet.security;

import android.security.KeyPairGeneratorSpec;
import android.security.keystore.KeyGenParameterSpec;

import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.math.BigInteger;
import java.security.*;
import java.security.cert.Certificate;
import java.security.spec.AlgorithmParameterSpec;
import java.security.spec.ECGenParameterSpec;
import java.util.Date;
import java.util.Enumeration;
import javax.crypto.KeyGenerator;
import javax.crypto.KeyGeneratorSpi;
import javax.crypto.SecretKey;
import javax.security.auth.x500.X500Principal;

/** Software JCA adapter. Registered last so ordinary exportable keys use platform providers. */
@SuppressWarnings("deprecation")
public final class HostKeyStore extends Provider {
    static final String NAME = "AndroidKeyStore";

    static void install() {
        if (Security.getProvider(NAME) != null) return;
        // BC assumes a key can always be encoded. Match Android's placement of
        // the handle-only provider before BC, keeping default generators intact.
        Provider[] providers = Security.getProviders();
        int position = 1;
        for (Provider provider : providers) {
            if ("BC".equals(provider.getName())) break;
            ++position;
        }
        Security.insertProviderAt(new Operations(), position);
        Security.addProvider(new HostKeyStore());
    }

    private static final class Operations extends Provider {
        Operations() {
            super("AndroidKeyStoreBCWorkaround", 1.0, "Artlet key handle operations");
            KeyOperations.register(this);
        }
    }

    private HostKeyStore() {
        super(NAME, 1.0, "Artlet software AndroidKeyStore");
        put("KeyStore." + NAME, Store.class.getName());
        put("SecretKeyFactory.AES", KeyMetadata.AES.class.getName());
        put("SecretKeyFactory.HmacSHA256", KeyMetadata.HMAC.class.getName());
        put("KeyFactory.RSA", KeyMetadata.RSA.class.getName());
        put("KeyFactory.EC", KeyMetadata.EC.class.getName());
        put("KeyGenerator.AES", AES.class.getName());
        put("KeyGenerator.HmacSHA256", HMAC.class.getName());
        put("KeyPairGenerator.RSA", RSA.class.getName());
        put("KeyPairGenerator.EC", EC.class.getName());
    }

    public static final class Store extends KeyStoreSpi {
        @Override public void engineLoad(InputStream in, char[] password) throws IOException {
            if (in != null || password != null) throw new IOException("Expected load(null, null)");
            KeyVault.load();
        }
        @Override public void engineStore(OutputStream out, char[] password) throws IOException {
            throw new IOException("AndroidKeyStore does not support export");
        }
        @Override public Key engineGetKey(String alias, char[] password) throws UnrecoverableKeyException {
            if (password != null && password.length > 0) throw new UnrecoverableKeyException();
            KeyVault.Entry e = KeyVault.find(alias);
            return e == null ? null : e.handle;
        }
        @Override public Certificate engineGetCertificate(String alias) {
            KeyVault.Entry e = KeyVault.find(alias);
            return e == null ? null : e.certificate;
        }
        @Override public Certificate[] engineGetCertificateChain(String alias) {
            Certificate cert = engineGetCertificate(alias);
            return cert == null ? null : new Certificate[]{cert};
        }
        @Override public String engineGetCertificateAlias(Certificate cert) {
            if (cert == null) return null;
            Enumeration<String> names = engineAliases();
            while (names.hasMoreElements()) {
                String alias = names.nextElement();
                if (cert.equals(engineGetCertificate(alias))) return alias;
            }
            return null;
        }
        @Override public Date engineGetCreationDate(String alias) {
            KeyVault.Entry e = KeyVault.find(alias);
            return e == null ? null : new Date(e.policy.created);
        }
        @Override public Enumeration<String> engineAliases() { return KeyVault.aliases(); }
        @Override public boolean engineContainsAlias(String alias) { return KeyVault.find(alias) != null; }
        @Override public boolean engineIsKeyEntry(String alias) { return engineContainsAlias(alias); }
        @Override public boolean engineIsCertificateEntry(String alias) { return false; }
        @Override public int engineSize() { return KeyVault.size(); }
        @Override public void engineDeleteEntry(String alias) throws KeyStoreException { KeyVault.delete(alias); }
        @Override public void engineSetKeyEntry(String alias, Key key, char[] password, Certificate[] chain)
                throws KeyStoreException { throw new KeyStoreException("Key import unavailable"); }
        @Override public void engineSetKeyEntry(String alias, byte[] key, Certificate[] chain)
                throws KeyStoreException { throw new KeyStoreException("Key import unavailable"); }
        @Override public void engineSetCertificateEntry(String alias, Certificate cert)
                throws KeyStoreException { throw new KeyStoreException("Certificate import unavailable"); }
    }

    public static final class AES extends Symmetric { public AES() { super("AES"); } }
    public static final class HMAC extends Symmetric { public HMAC() { super("HmacSHA256"); } }
    public static final class RSA extends Pair { public RSA() { super("RSA"); } }
    public static final class EC extends Pair { public EC() { super("EC"); } }

    private abstract static class Symmetric extends KeyGeneratorSpi {
        private final String algorithm;
        private Policy policy;
        Symmetric(String algorithm) { this.algorithm = algorithm; }
        @Override protected void engineInit(SecureRandom random) {
            throw new InvalidParameterException("KeyGenParameterSpec required");
        }
        @Override protected void engineInit(int size, SecureRandom random) { engineInit(random); }
        @Override protected void engineInit(AlgorithmParameterSpec spec, SecureRandom random)
                throws InvalidAlgorithmParameterException {
            policy = null;
            policy = new Policy(algorithm, spec);
        }
        @Override protected SecretKey engineGenerateKey() {
            if (policy == null) throw new IllegalStateException("Generator not initialized");
            try {
                KeyGenerator generator = KeyGenerator.getInstance(algorithm);
                if (NAME.equals(generator.getProvider().getName())) throw new NoSuchAlgorithmException();
                generator.init(policy.size, new SecureRandom());
                return (SecretKey) KeyVault.put(new KeyVault.Entry(policy, generator.generateKey(), null));
            } catch (GeneralSecurityException failure) {
                throw new ProviderException("Cannot generate symmetric key", failure);
            }
        }
    }

    private abstract static class Pair extends KeyPairGeneratorSpi {
        private final String algorithm;
        private AlgorithmParameterSpec spec;
        private Policy policy;
        private KeyPairGenerator generator;
        Pair(String algorithm) { this.algorithm = algorithm; }

        @Override public void initialize(int size, SecureRandom random) {
            throw new InvalidParameterException("Android key generation parameters required");
        }

        @Override public void initialize(AlgorithmParameterSpec spec, SecureRandom random)
                throws InvalidAlgorithmParameterException {
            generator = null;
            this.spec = spec;
            policy = new Policy(algorithm, spec);
            AlgorithmParameterSpec params = spec instanceof KeyGenParameterSpec
                    ? ((KeyGenParameterSpec) spec).getAlgorithmParameterSpec()
                    : ((KeyPairGeneratorSpec) spec).getAlgorithmParameterSpec();
            try {
                KeyPairGenerator g = KeyPairGenerator.getInstance(algorithm, "AndroidOpenSSL");
                if (params == null && algorithm.equals("EC"))
                    params = new ECGenParameterSpec("secp" + policy.size + "r1");
                if (params == null) g.initialize(policy.size);
                else g.initialize(params);
                generator = g;
            } catch (NoSuchAlgorithmException | NoSuchProviderException unsupported) {
                throw new InvalidAlgorithmParameterException(unsupported);
            }
        }

        @Override public KeyPair generateKeyPair() {
            if (generator == null) throw new IllegalStateException("Generator not initialized");
            KeyPair pair = generator.generateKeyPair();
            try {
                Certificate cert = certificate(pair, spec);
                Key handle = KeyVault.put(new KeyVault.Entry(policy, pair.getPrivate(), cert));
                return new KeyPair(pair.getPublic(), (PrivateKey) handle);
            } catch (ReflectiveOperationException failure) {
                throw new ProviderException("Cannot build key certificate", failure);
            }
        }
    }

    // Use the X.509 builder already shipped in the platform Bouncy Castle jar.
    // It is not part of the public Android SDK used by javac.
    private static Certificate certificate(KeyPair pair, AlgorithmParameterSpec params)
            throws ReflectiveOperationException {
        KeyGenParameterSpec modern = params instanceof KeyGenParameterSpec ? (KeyGenParameterSpec) params : null;
        KeyPairGeneratorSpec legacy = modern == null ? (KeyPairGeneratorSpec) params : null;
        X500Principal subject = modern != null ? modern.getCertificateSubject() : legacy.getSubjectDN();
        BigInteger serial = modern != null ? modern.getCertificateSerialNumber() : legacy.getSerialNumber();
        Date before = modern != null ? modern.getCertificateNotBefore() : legacy.getStartDate();
        Date after = modern != null ? modern.getCertificateNotAfter() : legacy.getEndDate();
        Class<?> type = Class.forName("com.android.org.bouncycastle.x509.X509V3CertificateGenerator");
        Object builder = type.getConstructor().newInstance();
        type.getMethod("setSerialNumber", BigInteger.class).invoke(builder, serial);
        type.getMethod("setSubjectDN", X500Principal.class).invoke(builder, subject);
        type.getMethod("setIssuerDN", X500Principal.class).invoke(builder, subject);
        type.getMethod("setNotBefore", Date.class).invoke(builder, before);
        type.getMethod("setNotAfter", Date.class).invoke(builder, after);
        type.getMethod("setPublicKey", PublicKey.class).invoke(builder, pair.getPublic());
        String signature = "RSA".equals(pair.getPrivate().getAlgorithm()) ? "SHA256withRSA" : "SHA256withECDSA";
        type.getMethod("setSignatureAlgorithm", String.class).invoke(builder, signature);
        return (Certificate) type.getMethod("generate", PrivateKey.class).invoke(builder, pair.getPrivate());
    }
}
