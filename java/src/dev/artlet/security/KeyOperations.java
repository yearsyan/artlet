package dev.artlet.security;

import java.nio.ByteBuffer;
import java.security.*;
import java.security.spec.AlgorithmParameterSpec;
import javax.crypto.*;
import javax.crypto.spec.OAEPParameterSpec;

import static android.security.keystore.KeyProperties.*;

/** Dispatch only host handles. Delegate cryptographic operations to Conscrypt. */
public final class KeyOperations {
    private static final String PLATFORM = "AndroidOpenSSL";

    static void register(Provider provider) {
        add(provider, "Cipher.AES/GCM/NoPadding", Gcm.class, KeyVault.Secret.class);
        add(provider, "Cipher.AES/CBC/PKCS7Padding", Cbc.class, KeyVault.Secret.class);
        add(provider, "Cipher.AES/CBC/PKCS5Padding", Cbc.class, KeyVault.Secret.class);
        add(provider, "Cipher.AES/CBC/NoPadding", CbcRaw.class, KeyVault.Secret.class);
        add(provider, "Cipher.AES/CTR/NoPadding", Ctr.class, KeyVault.Secret.class);
        add(provider, "Cipher.RSA/ECB/PKCS1Padding", Pkcs1.class, KeyVault.Asymmetric.class);
        add(provider, "Cipher.RSA/ECB/OAEPPadding", Oaep.class, KeyVault.Asymmetric.class);
        add(provider, "Cipher.RSA/ECB/OAEPWithSHA-256AndMGF1Padding", Oaep256.class, KeyVault.Asymmetric.class);
        add(provider, "Signature.SHA256withRSA", RsaSignature.class, KeyVault.Asymmetric.class);
        add(provider, "Signature.SHA256withECDSA", EcSignature.class, KeyVault.Asymmetric.class);
        add(provider, "Mac.HmacSHA256", Hmac.class, KeyVault.Secret.class);
    }

    private static void add(Provider p, String algorithm, Class<?> impl, Class<?> key) {
        p.put(algorithm, impl.getName());
        p.put(algorithm + " SupportedKeyClasses", key.getName());
    }

    public static final class Gcm extends Crypt { public Gcm() { super("AES/GCM/NoPadding"); } }
    public static final class Cbc extends Crypt { public Cbc() { super("AES/CBC/PKCS7Padding"); } }
    public static final class CbcRaw extends Crypt { public CbcRaw() { super("AES/CBC/NoPadding"); } }
    public static final class Ctr extends Crypt { public Ctr() { super("AES/CTR/NoPadding"); } }
    public static final class Pkcs1 extends Crypt { public Pkcs1() { super("RSA/ECB/PKCS1Padding"); } }
    public static final class Oaep extends Crypt { public Oaep() { super("RSA/ECB/OAEPPadding"); } }
    public static final class Oaep256 extends Crypt {
        public Oaep256() { super("RSA/ECB/OAEPWithSHA-256AndMGF1Padding"); }
    }

    private abstract static class Crypt extends CipherSpi {
        private final Cipher cipher;
        private final String[] parts;
        Crypt(String name) {
            parts = name.split("/");
            try {
                cipher = Cipher.getInstance(name, PLATFORM);
            } catch (GeneralSecurityException unavailable) {
                throw new ProviderException(unavailable);
            }
        }

        @Override protected void engineSetMode(String mode) throws NoSuchAlgorithmException {
            if (!mode.equalsIgnoreCase(parts[1])) throw new NoSuchAlgorithmException(mode);
        }
        @Override protected void engineSetPadding(String padding) throws NoSuchPaddingException {
            if (!padding.equalsIgnoreCase(parts[2])) throw new NoSuchPaddingException(padding);
        }
        @Override protected int engineGetBlockSize() { return cipher.getBlockSize(); }
        @Override protected int engineGetOutputSize(int n) { return cipher.getOutputSize(n); }
        @Override protected byte[] engineGetIV() { return cipher.getIV(); }
        @Override protected AlgorithmParameters engineGetParameters() { return cipher.getParameters(); }

        @Override protected void engineInit(int mode, Key key, SecureRandom random) throws InvalidKeyException {
            try {
                engineInit(mode, key, (AlgorithmParameterSpec) null, random);
            } catch (InvalidAlgorithmParameterException e) {
                throw new InvalidKeyException(e);
            }
        }

        @Override protected void engineInit(int mode, Key key, AlgorithmParameters params, SecureRandom random)
                throws InvalidKeyException, InvalidAlgorithmParameterException {
            if (params == null) {
                engineInit(mode, key, random);
                return;
            }
            try {
                Class<? extends AlgorithmParameterSpec> type = parts[0].equals("RSA")
                        ? OAEPParameterSpec.class : parts[1].equals("GCM")
                        ? javax.crypto.spec.GCMParameterSpec.class : javax.crypto.spec.IvParameterSpec.class;
                engineInit(mode, key, params.getParameterSpec(type), random);
            } catch (java.security.spec.InvalidParameterSpecException e) {
                throw new InvalidAlgorithmParameterException(e);
            }
        }

        @Override protected void engineInit(int mode, Key key, AlgorithmParameterSpec spec, SecureRandom random)
                throws InvalidKeyException, InvalidAlgorithmParameterException {
            if (mode != Cipher.ENCRYPT_MODE && mode != Cipher.DECRYPT_MODE)
                throw new InvalidKeyException("Unsupported key operation");
            boolean encrypt = mode == Cipher.ENCRYPT_MODE;
            if (encrypt && key instanceof PublicKey && parts[0].equals("RSA")) {
                cipher.init(mode, key, spec, random);
                return;
            }
            KeyVault.Entry e = KeyVault.unwrap(key);
            Policy p = e.policy;
            if (!parts[0].equals(p.algorithm)) throw new InvalidKeyException("Key algorithm mismatch");
            p.check(encrypt ? PURPOSE_ENCRYPT : PURPOSE_DECRYPT);
            if ("AES".equals(p.algorithm)) {
                Policy.require(p.modes, parts[1]);
                Policy.require(p.encryption, parts[2]);
                if (encrypt && p.randomized && spec != null)
                    throw new InvalidAlgorithmParameterException("Caller-supplied IV not permitted");
            } else {
                if (encrypt) throw new InvalidKeyException("RSA public key required");
                if (parts[2].startsWith("OAEP")) {
                    Policy.require(p.encryption, "OAEPPadding");
                    String digest = spec instanceof OAEPParameterSpec
                            ? ((OAEPParameterSpec) spec).getDigestAlgorithm()
                            : parts[2].contains("256") ? "SHA-256" : "SHA-1";
                    Policy.require(p.digests, digest);
                } else {
                    Policy.require(p.encryption, parts[2]);
                }
            }
            cipher.init(mode, e.material, spec, random);
        }

        @Override protected void engineUpdateAAD(byte[] data, int start, int length) {
            cipher.updateAAD(data, start, length);
        }
        @Override protected void engineUpdateAAD(ByteBuffer buffer) { cipher.updateAAD(buffer); }
        @Override protected byte[] engineUpdate(byte[] data, int start, int length) {
            return cipher.update(data, start, length);
        }
        @Override protected int engineUpdate(byte[] data, int start, int length, byte[] out, int offset)
                throws ShortBufferException { return cipher.update(data, start, length, out, offset); }
        @Override protected byte[] engineDoFinal(byte[] data, int start, int length)
                throws BadPaddingException, IllegalBlockSizeException {
            return data == null ? cipher.doFinal() : cipher.doFinal(data, start, length);
        }
        @Override protected int engineDoFinal(byte[] data, int start, int length, byte[] out, int offset)
                throws BadPaddingException, IllegalBlockSizeException, ShortBufferException {
            return data == null ? cipher.doFinal(out, offset) : cipher.doFinal(data, start, length, out, offset);
        }
    }

    public static final class RsaSignature extends Signing { public RsaSignature() { super("RSA"); } }
    public static final class EcSignature extends Signing { public EcSignature() { super("EC"); } }

    @SuppressWarnings("deprecation")
    private abstract static class Signing extends SignatureSpi {
        private final Signature signer;
        private final String algorithm;
        Signing(String algorithm) {
            this.algorithm = algorithm;
            try {
                signer = Signature.getInstance(algorithm.equals("RSA") ? "SHA256withRSA" : "SHA256withECDSA",
                        PLATFORM);
            } catch (GeneralSecurityException unavailable) {
                throw new ProviderException(unavailable);
            }
        }
        @Override protected void engineInitSign(PrivateKey key) throws InvalidKeyException {
            KeyVault.Entry e = KeyVault.unwrap(key);
            if (!e.policy.algorithm.equals(algorithm)) throw new InvalidKeyException("Key algorithm mismatch");
            e.policy.check(PURPOSE_SIGN);
            Policy.require(e.policy.digests, "SHA-256");
            if (algorithm.equals("RSA")) Policy.require(e.policy.signatures, "PKCS1");
            signer.initSign((PrivateKey) e.material);
        }
        @Override protected void engineInitVerify(PublicKey key) throws InvalidKeyException {
            signer.initVerify(key);
        }
        @Override protected void engineUpdate(byte b) throws SignatureException { signer.update(b); }
        @Override protected void engineUpdate(byte[] b, int start, int n) throws SignatureException {
            signer.update(b, start, n);
        }
        @Override protected byte[] engineSign() throws SignatureException { return signer.sign(); }
        @Override protected boolean engineVerify(byte[] bytes) throws SignatureException {
            return signer.verify(bytes);
        }
        @Override protected void engineSetParameter(String key, Object value) {
            throw new InvalidParameterException();
        }
        @Override protected Object engineGetParameter(String key) { throw new InvalidParameterException(); }
    }

    public static final class Hmac extends MacSpi {
        private final Mac mac;
        public Hmac() throws GeneralSecurityException {
            mac = Mac.getInstance("HmacSHA256", PLATFORM);
        }
        @Override protected void engineInit(Key key, AlgorithmParameterSpec params)
                throws InvalidKeyException, InvalidAlgorithmParameterException {
            KeyVault.Entry e = KeyVault.unwrap(key);
            if (!e.policy.algorithm.equals("HmacSHA256")) throw new InvalidKeyException("Expected HMAC key");
            e.policy.check(PURPOSE_SIGN);
            mac.init(e.material, params);
        }
        @Override protected int engineGetMacLength() { return mac.getMacLength(); }
        @Override protected void engineUpdate(byte b) { mac.update(b); }
        @Override protected void engineUpdate(byte[] data, int start, int n) { mac.update(data, start, n); }
        @Override protected byte[] engineDoFinal() { return mac.doFinal(); }
        @Override protected void engineReset() { mac.reset(); }
    }
}
