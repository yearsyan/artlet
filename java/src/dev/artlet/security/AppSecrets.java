package dev.artlet.security;

import dev.artlet.services.DeviceState;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.attribute.PosixFilePermissions;
import java.security.GeneralSecurityException;
import java.security.SecureRandom;
import java.util.Arrays;

import javax.crypto.Cipher;
import javax.crypto.spec.GCMParameterSpec;
import javax.crypto.spec.SecretKeySpec;

/**
 * Software storage for the single APK process. Keeps the host wrapping key and
 * sealed stores under <data-dir>/host/secure/ (outside all guest VFS mounts),
 * with optional external override via ARTLET_STATE_HOME.
 */
public final class AppSecrets {
    public enum Store { KEYS, COOKIES }
    private static final int VERSION = 1;
    private static final int LIMIT = 16 * 1024 * 1024;
    private static volatile AppSecrets instance;

    private final Path directory;
    private final String identity;
    private final SecretKeySpec wrappingKey;

    public static synchronized void install(DeviceState state) {
        if (instance != null) return;
        instance = new AppSecrets(state);
        HostKeyStore.install();
    }

    public static AppSecrets get() { return instance; }

    private static boolean isUnderAny(Path candidate, File... roots) throws IOException {
        for (File r : roots) {
            if (r == null) continue;
            Path p = r.getCanonicalFile().toPath();
            if (candidate.startsWith(p)) return true;
        }
        return false;
    }

    private AppSecrets(DeviceState state) {
        String name = state.packageName;
        if (name == null || !name.matches("[A-Za-z0-9_.]+")) {
            throw new IllegalArgumentException("Invalid package for app storage");
        }
        File container = state.containerDir.getAbsoluteFile();
        try {
            container = container.getCanonicalFile();
        } catch (IOException unavailable) {
            throw new IllegalStateException("Cannot resolve data directory", unavailable);
        }
        identity = container.getPath() + "\0" + state.logicalUid + "\0" + name;
        directory = container.toPath().resolve("host").resolve("secure")
                .resolve(state.logicalUid + "-" + name);
        String root = System.getenv("ARTLET_STATE_HOME");
        if (root == null || root.isEmpty()) {
            root = container.toPath().resolve("host").resolve("secure").toString();
        }
        SecretKeySpec key = null;
        try {
            File rootFile = new File(root);
            if (!rootFile.isAbsolute()) {
                throw new IOException("Invalid private state location");
            }
            Path canonicalRoot = rootFile.getCanonicalFile().toPath();
            if (isUnderAny(canonicalRoot,
                    state.dataDir,
                    new File(container, "device_protected"),
                    new File(container, "storage"),
                    new File(container, "ext_files"),
                    new File(container, "ext_cache"),
                    new File(container, "obb"),
                    new File(container, "tmp"))) {
                throw new IOException("Private state location must not reside inside guest mounts");
            }
            // Never replace a missing key when encrypted data still needs it.
            boolean fresh = Files.notExists(file(Store.KEYS), LinkOption.NOFOLLOW_LINKS)
                    && Files.notExists(file(Store.COOKIES), LinkOption.NOFOLLOW_LINKS);
            key = loadKey(new File(root, "storage.key").toPath(), fresh);
        } catch (IOException | SecurityException unavailable) {
            System.err.println("[Artlet][AppSecrets] Private storage unavailable ("
                    + unavailable.getClass().getSimpleName() + ")");
        }
        wrappingKey = key;
    }

    private static void privateDirectory(Path dir) throws IOException {
        if (Files.isSymbolicLink(dir)) throw new IOException("Invalid state directory");
        Files.createDirectories(dir, PosixFilePermissions.asFileAttribute(
                PosixFilePermissions.fromString("rwx------")));
        if (!Files.getPosixFilePermissions(dir, LinkOption.NOFOLLOW_LINKS)
                .equals(PosixFilePermissions.fromString("rwx------"))) {
            throw new IOException("State directory must be owner-only");
        }
    }

    private static Path temporary(Path dir, byte[] data) throws IOException {
        // Use java.io for creation on both hosts. The Android NIO open flags
        // are Linux constants and do not select O_CREAT on Darwin.
        File file = File.createTempFile(".write-", ".tmp", dir.toFile());
        Path temp = file.toPath();
        try (FileOutputStream stream = new FileOutputStream(file)) {
            Files.setPosixFilePermissions(temp, PosixFilePermissions.fromString("rw-------"));
            stream.write(data);
            stream.getFD().sync();
        } catch (IOException failure) {
            Files.deleteIfExists(temp);
            throw failure;
        }
        return temp;
    }

    private static SecretKeySpec loadKey(Path keyFile, boolean create) throws IOException {
        Path dir = keyFile.getParent();
        privateDirectory(dir);
        if (create && Files.notExists(keyFile, LinkOption.NOFOLLOW_LINKS)) {
            byte[] raw = new byte[32];
            new SecureRandom().nextBytes(raw);
            Path temp;
            try {
                temp = temporary(dir, raw);
            } finally {
                Arrays.fill(raw, (byte) 0);
            }
            try {
                // Publish only a complete key, without replacing a concurrent winner.
                Files.createLink(keyFile, temp);
            } catch (java.nio.file.FileAlreadyExistsException race) {
                // Read the existing key below.
            } finally {
                Files.deleteIfExists(temp);
            }
        }
        if (!Files.isRegularFile(keyFile, LinkOption.NOFOLLOW_LINKS)
                || !Files.getPosixFilePermissions(keyFile, LinkOption.NOFOLLOW_LINKS)
                        .equals(PosixFilePermissions.fromString("rw-------"))
                || Files.size(keyFile) != 32) throw new IOException("Invalid host wrapping key");
        byte[] raw = Files.readAllBytes(keyFile);
        try {
            return new SecretKeySpec(raw, "AES");
        } finally {
            Arrays.fill(raw, (byte) 0);
        }
    }

    private Cipher cipher(Store store, byte[] nonce, int mode) throws GeneralSecurityException, IOException {
        if (wrappingKey == null) throw new IOException("Private storage unavailable");
        Cipher cipher = Cipher.getInstance("AES/GCM/NoPadding", "AndroidOpenSSL");
        cipher.init(mode, wrappingKey, new GCMParameterSpec(128, nonce));
        cipher.updateAAD((identity + "\0" + store + "\0" + VERSION).getBytes(StandardCharsets.UTF_8));
        return cipher;
    }

    private Path file(Store store) throws IOException {
        if (Files.isSymbolicLink(directory.getParent()) || Files.isSymbolicLink(directory)) {
            throw new IOException("Invalid app state directory");
        }
        return directory.resolve(store == Store.KEYS ? "keys.bin" : "cookies.bin");
    }

    private static int storeId(Store store) {
        return store == Store.KEYS ? 0 : 1;
    }

    private static native byte[] readHostStore(int storeId) throws IOException;
    private static native void writeHostStore(int storeId, byte[] sealed) throws IOException;

    public synchronized byte[] read(Store store) throws IOException, GeneralSecurityException {
        byte[] bytes = readHostStore(storeId(store));
        if (bytes == null) return null;
        if (bytes.length < 29 || bytes[0] != VERSION) throw new IOException("Unknown state format");
        return cipher(store, Arrays.copyOfRange(bytes, 1, 13), Cipher.DECRYPT_MODE)
                .doFinal(bytes, 13, bytes.length - 13);
    }

    public synchronized void write(Store store, byte[] data) throws IOException, GeneralSecurityException {
        if (data == null) {
            writeHostStore(storeId(store), null);
            return;
        }
        if (data.length > LIMIT) throw new IOException("App state size limit exceeded");
        byte[] nonce = new byte[12];
        new SecureRandom().nextBytes(nonce);
        byte[] sealed = cipher(store, nonce, Cipher.ENCRYPT_MODE).doFinal(data);
        byte[] framed = ByteBuffer.allocate(13 + sealed.length)
                .put((byte) VERSION).put(nonce).put(sealed).array();
        writeHostStore(storeId(store), framed);
    }
}
