package dev.artlet.security;

import android.security.KeyPairGeneratorSpec;
import android.security.keystore.KeyGenParameterSpec;
import android.security.keystore.KeyProperties;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.security.InvalidAlgorithmParameterException;
import java.security.InvalidKeyException;
import java.security.spec.AlgorithmParameterSpec;
import java.security.spec.ECGenParameterSpec;
import java.security.spec.RSAKeyGenParameterSpec;
import java.util.Date;

import static android.security.keystore.KeyProperties.*;

/** Persist Android authorizations with the key. Unsupported guarantees fail at initialization. */
@SuppressWarnings("deprecation")
final class Policy {
    final String alias, algorithm;
    final int size, purposes;
    final long created, start, originateUntil, consumeUntil;
    final boolean randomized;
    final String[] modes, encryption, signatures, digests;

    Policy(String algorithm, AlgorithmParameterSpec spec) throws InvalidAlgorithmParameterException {
        this.algorithm = algorithm;
        created = System.currentTimeMillis();
        int requested;
        AlgorithmParameterSpec params;
        if (spec instanceof KeyGenParameterSpec) {
            KeyGenParameterSpec p = (KeyGenParameterSpec) spec;
            if (p.isStrongBoxBacked() || p.getAttestationChallenge() != null
                    || p.getAttestKeyAlias() != null || p.isDevicePropertiesAttestationIncluded()
                    || p.isUserAuthenticationRequired() || p.isUserConfirmationRequired()
                    || p.isUserPresenceRequired() || p.isUnlockedDeviceRequired()
                    || p.getMaxUsageCount() != KeyProperties.UNRESTRICTED_USAGE_COUNT) {
                throw new InvalidAlgorithmParameterException("Requested key protection unavailable on host");
            }
            alias = p.getKeystoreAlias();
            purposes = p.getPurposes();
            randomized = p.isRandomizedEncryptionRequired();
            modes = p.getBlockModes();
            encryption = p.getEncryptionPaddings();
            signatures = p.getSignaturePaddings();
            digests = p.isDigestsSpecified() ? p.getDigests()
                    : algorithm.equals("HmacSHA256") ? new String[]{"SHA-256"} : new String[0];
            start = time(p.getKeyValidityStart());
            originateUntil = time(p.getKeyValidityForOriginationEnd());
            consumeUntil = time(p.getKeyValidityForConsumptionEnd());
            requested = p.getKeySize();
            params = p.getAlgorithmParameterSpec();
        } else if (spec instanceof KeyPairGeneratorSpec && algorithm.equals("RSA")) {
            KeyPairGeneratorSpec p = (KeyPairGeneratorSpec) spec;
            if (p.isEncryptionRequired()) {
                throw new InvalidAlgorithmParameterException("Device lock required");
            }
            alias = p.getKeystoreAlias();
            purposes = PURPOSE_ENCRYPT | PURPOSE_DECRYPT | PURPOSE_SIGN | PURPOSE_VERIFY;
            randomized = true;
            modes = new String[0];
            encryption = new String[]{"PKCS1Padding", "OAEPPadding"};
            signatures = new String[]{"PKCS1"};
            digests = new String[]{"SHA-256", "SHA-384", "SHA-512"};
            start = originateUntil = consumeUntil = 0;
            requested = p.getKeySize();
            params = p.getAlgorithmParameterSpec();
        } else {
            throw new InvalidAlgorithmParameterException("Expected Android key generation parameters");
        }
        if (alias == null || alias.isEmpty() || purposes == 0 || (purposes & ~(PURPOSE_SIGN | PURPOSE_VERIFY
                | PURPOSE_ENCRYPT | PURPOSE_DECRYPT)) != 0) {
            throw new InvalidAlgorithmParameterException("Invalid alias or unsupported key purpose");
        }
        if (params != null) {
            int actual;
            if (algorithm.equals("RSA") && params instanceof RSAKeyGenParameterSpec) {
                actual = ((RSAKeyGenParameterSpec) params).getKeysize();
            } else if (algorithm.equals("EC") && params instanceof ECGenParameterSpec) {
                String name = ((ECGenParameterSpec) params).getName();
                if (name.equalsIgnoreCase("secp256r1") || name.equalsIgnoreCase("prime256v1")) actual = 256;
                else if (name.equalsIgnoreCase("secp384r1")) actual = 384;
                else if (name.equalsIgnoreCase("secp521r1")) actual = 521;
                else throw new InvalidAlgorithmParameterException("Unsupported EC curve");
            } else {
                throw new InvalidAlgorithmParameterException("Unsupported key generation parameters");
            }
            if (requested >= 0 && requested != actual) invalidSize();
            requested = actual;
        }
        if (algorithm.equals("RSA")) {
            size = requested < 0 ? 2048 : requested;
            if (size < 2048 || size > 4096 || size % 8 != 0) invalidSize();
        } else if (algorithm.equals("AES")) {
            size = requested < 0 ? 256 : requested;
            if (size != 128 && size != 192 && size != 256) invalidSize();
            if (randomized && (purposes & PURPOSE_ENCRYPT) != 0 && contains(modes, "ECB"))
                throw new InvalidAlgorithmParameterException("ECB cannot be randomized");
        } else if (algorithm.equals("EC")) {
            size = requested < 0 ? 256 : requested;
            if (size != 256 && size != 384 && size != 521) invalidSize();
        } else {
            size = requested < 0 ? 256 : requested;
            if (size < 64 || size > 4096 || size % 8 != 0) invalidSize();
            if (digests.length > 0 && (digests.length != 1 || !contains(digests, "SHA-256")))
                throw new InvalidAlgorithmParameterException("Mismatched HMAC digest");
        }
    }

    private static void invalidSize() throws InvalidAlgorithmParameterException {
        throw new InvalidAlgorithmParameterException("Unsupported key size");
    }

    private static long time(Date date) { return date == null ? 0 : date.getTime(); }

    void check(int purpose) throws InvalidKeyException {
        long now = System.currentTimeMillis();
        long end = purpose == PURPOSE_SIGN || purpose == PURPOSE_ENCRYPT ? originateUntil : consumeUntil;
        if ((purposes & purpose) == 0 || now < start || (end != 0 && now > end))
            throw new InvalidKeyException("Key not authorized for this operation");
    }

    static boolean contains(String[] values, String wanted) {
        for (String value : values) if (value.equalsIgnoreCase(wanted)) return true;
        return false;
    }

    static void require(String[] values, String wanted) throws InvalidKeyException {
        if (!contains(values, wanted)) throw new InvalidKeyException("Key parameter not authorized");
    }

    Policy(DataInputStream in) throws IOException {
        alias = in.readUTF();
        algorithm = in.readUTF();
        size = in.readInt();
        purposes = in.readInt();
        created = in.readLong();
        start = in.readLong();
        originateUntil = in.readLong();
        consumeUntil = in.readLong();
        randomized = in.readBoolean();
        modes = read(in);
        encryption = read(in);
        signatures = read(in);
        digests = read(in);
    }

    private static String[] read(DataInputStream in) throws IOException {
        String[] values = new String[in.readUnsignedShort()];
        for (int i = 0; i < values.length; ++i) values[i] = in.readUTF();
        return values;
    }

    void save(DataOutputStream out) throws IOException {
        out.writeUTF(alias);
        out.writeUTF(algorithm);
        out.writeInt(size);
        out.writeInt(purposes);
        out.writeLong(created);
        out.writeLong(start);
        out.writeLong(originateUntil);
        out.writeLong(consumeUntil);
        out.writeBoolean(randomized);
        for (String[] list : new String[][]{modes, encryption, signatures, digests}) {
            out.writeShort(list.length);
            for (String item : list) out.writeUTF(item);
        }
    }
}
