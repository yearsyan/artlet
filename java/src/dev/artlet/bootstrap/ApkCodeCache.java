package dev.artlet.bootstrap;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.Enumeration;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.concurrent.Callable;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.FutureTask;
import java.util.zip.CRC32;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/** One APK per VM. The early workers must use libcore only, before framework JNI registration. */
final class ApkCodeCache {
    // Bound expansion on disk independently of the number of open DEX streams.
    private static final int MAX_DEX_FILES = 64;
    private static final long MAX_DEX_BYTES = 512L << 20;
    private static final int MAX_DEX_WORKERS = 4;
    private static final long BYTES_PER_WORKER = 32L << 20;
    private static ApkCodeCache pending;

    private final String apk;
    private final File data;
    private final String abi;
    private FutureTask<String> libraries;
    private FutureTask<DexFiles> dex;

    private ApkCodeCache(String apk, File data, String abi) {
        this.apk = apk;
        this.data = data;
        this.abi = abi;
    }

    // Called from art_vm.cpp on the same thread that will later consume the result.
    static void start(String apk, String data, String abi) {
        ApkCodeCache cache = new ApkCodeCache(apk, new File(data), abi);
        pending = cache;
        if (Boolean.getBoolean("artlet.native_bridge")) {
            cache.libraries = launch("ArtletLibraries", cache::extractLibraries);
        }
        cache.dex = launch("ArtletDex", cache::extractDex);
    }

    private static <T> FutureTask<T> launch(String name, Callable<T> job) {
        FutureTask<T> task = new FutureTask<>(job);
        Thread worker = new Thread(task, name);
        worker.setDaemon(true);
        worker.start();
        return task;
    }

    static ApkCodeCache take(String apk, File data, String abi) {
        ApkCodeCache cache = pending;
        pending = null;
        if (cache != null && cache.apk.equals(apk) && cache.data.equals(data) && cache.abi.equals(abi)) {
            return cache;
        }
        return new ApkCodeCache(apk, data, abi);
    }

    private String apkLibraryPath() {
        return apk + "!/lib/" + abi;
    }

    String librarySearchPath() throws InterruptedException {
        if (!Boolean.getBoolean("artlet.native_bridge")) return apkLibraryPath();
        if (libraries != null) {
            try {
                return libraries.get();
            } catch (ExecutionException ignored) {
                // Retry synchronously now that the runtime and services are ready.
            }
        }
        try {
            return extractLibraries();
        } catch (IOException | ExecutionException | RuntimeException e) {
            // Never fall through to stale or partially updated native code.
            System.err.println("[Artlet][Bootstrap] Warning extracting APK native libs: " + e);
            return apkLibraryPath();
        }
    }

    String guestLibrarySearchPath(String guestApk, String guestLibDir) throws InterruptedException {
        String host = librarySearchPath();
        String hostApkLib = apkLibraryPath();
        String guestApkLib = guestApk + "!/lib/" + abi;
        String hostLibDir = new File(new File(new File(new File(data, "host"), "code"), "lib"), abi)
                .getAbsolutePath();
        String[] parts = host.split(java.util.regex.Pattern.quote(File.pathSeparator));
        StringBuilder out = new StringBuilder();
        for (String part : parts) {
            if (part.isEmpty()) continue;
            String mapped;
            if (part.equals(hostApkLib)) mapped = guestApkLib;
            else if (part.equals(hostLibDir)) mapped = guestLibDir;
            else mapped = part;
            if (out.length() > 0) out.append(File.pathSeparatorChar);
            out.append(mapped);
        }
        return out.length() > 0 ? out.toString() : guestApkLib;
    }

    static final class DexFiles {
        final List<File> files = new ArrayList<>();
        final int workers;
        boolean reused = true;

        DexFiles(int workers) {
            this.workers = workers;
        }
    }

    DexFiles awaitDex() throws InterruptedException {
        if (dex == null) return null;
        try {
            return dex.get();
        } catch (ExecutionException e) {
            System.err.println("[Artlet][Bootstrap] Using original APK for DEX: " + e.getCause());
            return null;
        }
    }

    private DexFiles extractDex() throws IOException, InterruptedException, ExecutionException {
        try (ZipFile zip = new ZipFile(apk)) {
            // Keep ART's ordinary path for uncompressed or nonstandard APKs.
            List<ZipEntry> entries = new ArrayList<>();
            long total = 0;
            for (int i = 1; ; i++) {
                ZipEntry entry = zip.getEntry(i == 1 ? "classes.dex" : "classes" + i + ".dex");
                if (entry == null) break;
                if (i > MAX_DEX_FILES || entry.getMethod() != ZipEntry.DEFLATED
                        || entry.getSize() <= 0 || entry.getSize() > MAX_DEX_BYTES - total) return null;
                entries.add(entry);
                total += entry.getSize();
            }
            if (entries.isEmpty() || data.getAbsolutePath().indexOf(File.pathSeparatorChar) >= 0) {
                return null;
            }
            File legacyDir = directory("host", "code", "dex");
            // Keep extracted DEX files strictly under the read-only host/code/dex mount while
            // preserving the /code_cache/artlet-dex/ suffix expected by Host ART parallel DEX open.
            File dir = directory("host", "code", "dex", "code_cache", "artlet-dex");
            cleanupLegacyFlatDex(legacyDir);
            int workers = Math.min(Math.min(MAX_DEX_WORKERS, Runtime.getRuntime().availableProcessors()),
                    Math.min(entries.size(), (int) (total / BYTES_PER_WORKER)));
            DexFiles result = new DexFiles(workers);
            // Build the class path in APK order, regardless of which stream finishes first.
            for (ZipEntry entry : entries) {
                result.files.add(new File(dir, entry.getName()).getAbsoluteFile());
            }
            if (verifyStamp(dir, entries, result.files, false)) {
                result.reused = true;
                return result;
            }
            if (workers < 2) {
                result.reused = prepareDexSlice(zip, entries, result.files, 0, 1);
                writeStamp(dir, entries, result.files);
                return result;
            }

            // ZipFile provides separate streams. Join every slice before closing it, including
            // on a corrupt entry. A failed slice sends the entire loader back to the APK.
            ExecutorService pool = Executors.newFixedThreadPool(workers, r -> {
                Thread worker = new Thread(r, "ArtletDexIO");
                worker.setDaemon(true);
                return worker;
            });
            try {
                List<Callable<Boolean>> jobs = new ArrayList<>(workers);
                for (int i = 0; i < workers; i++) {
                    int first = i;
                    jobs.add(() -> prepareDexSlice(zip, entries, result.files, first, workers));
                }
                for (Future<Boolean> job : pool.invokeAll(jobs)) {
                    result.reused &= job.get();
                }
            } finally {
                pool.shutdown();
            }
            writeStamp(dir, entries, result.files);
            return result;
        }
    }

    private static boolean prepareDexSlice(ZipFile zip, List<ZipEntry> entries, List<File> files,
                                           int first, int stride) throws IOException {
        boolean reused = true;
        byte[] buffer = new byte[65536];
        for (int i = first; i < entries.size(); i += stride) {
            reused &= materialize(zip, entries.get(i), files.get(i), false, buffer);
        }
        return reused;
    }

    private String extractLibraries() throws IOException, InterruptedException, ExecutionException {
        String prefix = "lib/" + abi + "/";
        Set<String> expected = new HashSet<>();
        List<ZipEntry> entries = new ArrayList<>();
        List<File> files = new ArrayList<>();
        long totalBytes = 0;
        boolean deflated = false;
        File dir = new File(new File(new File(new File(data, "host"), "code"), "lib"), abi);
        try (ZipFile zip = new ZipFile(apk)) {
            Enumeration<? extends ZipEntry> all = zip.entries();
            while (all.hasMoreElements()) {
                ZipEntry entry = all.nextElement();
                String name = entry.getName();
                if (!name.startsWith(prefix) || !name.endsWith(".so")) continue;
                String base = name.substring(prefix.length());
                if (base.contains("/") || base.contains("\\") || base.contains("..")) continue;
                if (expected.isEmpty()) dir = directory("host", "code", "lib", abi);
                if (!expected.add(base)) throw new IOException("Duplicate library entry");
                deflated |= entry.getMethod() != ZipEntry.STORED;
                entries.add(entry);
                files.add(new File(dir, base));
                if (entry.getSize() > 0) totalBytes += entry.getSize();
            }
            if (!entries.isEmpty() && !verifyStamp(dir, entries, files, true)) {
                int workers = Math.min(Math.min(MAX_DEX_WORKERS, Runtime.getRuntime().availableProcessors()),
                        Math.min(entries.size(), Math.max(1, (int) ((totalBytes + (8L << 20) - 1) / (8L << 20)))));
                if (workers < 2) {
                    prepareLibSlice(zip, entries, files, 0, 1);
                } else {
                    ExecutorService pool = Executors.newFixedThreadPool(workers, r -> {
                        Thread worker = new Thread(r, "ArtletLibIO");
                        worker.setDaemon(true);
                        return worker;
                    });
                    try {
                        List<Callable<Boolean>> jobs = new ArrayList<>(workers);
                        for (int i = 0; i < workers; i++) {
                            int first = i;
                            jobs.add(() -> prepareLibSlice(zip, entries, files, first, workers));
                        }
                        for (Future<Boolean> job : pool.invokeAll(jobs)) {
                            job.get();
                        }
                    } finally {
                        pool.shutdown();
                    }
                }
                writeStamp(dir, entries, files);
            }
        }
        // A package update can remove all native code for this ABI.
        if (Files.exists(dir.toPath(), LinkOption.NOFOLLOW_LINKS)) {
            if (expected.isEmpty()) directory("host", "code", "lib", abi);
            File[] existing = dir.listFiles();
            if (existing == null) throw new IOException("Cannot list APK library directory");
            for (File file : existing) {
                String name = file.getName();
                if ((name.endsWith(".so") && !expected.contains(name)) || name.endsWith(".so.tmp")
                        || name.equals(".artlet_abi_stamp")
                        || (expected.isEmpty() && name.equals(STAMP_FILE))) {
                    Files.deleteIfExists(file.toPath());
                }
            }
        }
        if (expected.isEmpty()) return apkLibraryPath();
        String path = dir.getAbsolutePath();
        return deflated ? path + File.pathSeparator + apkLibraryPath()
                        : apkLibraryPath() + File.pathSeparator + path;
    }

    private static final String STAMP_FILE = ".artlet-cache-stamp-v1";

    private static boolean prepareLibSlice(ZipFile zip, List<ZipEntry> entries, List<File> files,
                                           int first, int stride) throws IOException {
        boolean reused = true;
        byte[] buffer = new byte[65536];
        for (int i = first; i < entries.size(); i += stride) {
            reused &= materialize(zip, entries.get(i), files.get(i), true, buffer);
        }
        return reused;
    }

    private static void cleanupLegacyFlatDex(File legacyDir) {
        File[] children = legacyDir.listFiles();
        if (children == null) return;
        for (File child : children) {
            String name = child.getName();
            if (name.endsWith(".dex") && Files.isRegularFile(child.toPath(), LinkOption.NOFOLLOW_LINKS)) {
                child.delete();
            }
        }
    }

    // Fast warm-launch cache validation: verify the APK metadata and every ZIP entry's
    // size+CRC against our host-private stamp, plus stat each materialized file on disk.
    // Avoids re-reading hundreds of megabytes on every launch when the APK is unchanged.
    private boolean verifyStamp(File dir, List<ZipEntry> entries, List<File> files, boolean executable) {
        File stamp = new File(dir, STAMP_FILE);
        if (!Files.isRegularFile(stamp.toPath(), LinkOption.NOFOLLOW_LINKS)) return false;
        File apkFile = new File(apk);
        String expectedHeader = apkFile.getAbsolutePath() + "\t" + apkFile.length() + "\t"
                + apkFile.lastModified() + "\t" + entries.size();
        try {
            List<String> lines = Files.readAllLines(stamp.toPath(), java.nio.charset.StandardCharsets.UTF_8);
            if (lines.size() != entries.size() + 1 || !expectedHeader.equals(lines.get(0))) {
                return false;
            }
            for (int i = 0; i < entries.size(); i++) {
                ZipEntry entry = entries.get(i);
                File file = files.get(i);
                if (!Files.isRegularFile(file.toPath(), LinkOption.NOFOLLOW_LINKS)
                        || file.length() != entry.getSize()
                        || (executable ? !file.canExecute() : file.canWrite())) {
                    return false;
                }
                String expectedRow = file.getName() + "\t" + entry.getSize() + "\t"
                        + entry.getCrc() + "\t" + file.lastModified();
                if (!expectedRow.equals(lines.get(i + 1))) {
                    return false;
                }
            }
            return true;
        } catch (IOException | RuntimeException e) {
            return false;
        }
    }

    private void writeStamp(File dir, List<ZipEntry> entries, List<File> files) {
        File apkFile = new File(apk);
        StringBuilder sb = new StringBuilder(entries.size() * 64 + 128);
        sb.append(apkFile.getAbsolutePath()).append('\t')
                .append(apkFile.length()).append('\t')
                .append(apkFile.lastModified()).append('\t')
                .append(entries.size()).append('\n');
        for (int i = 0; i < entries.size(); i++) {
            ZipEntry entry = entries.get(i);
            File file = files.get(i);
            sb.append(file.getName()).append('\t')
                    .append(entry.getSize()).append('\t')
                    .append(entry.getCrc()).append('\t')
                    .append(file.lastModified()).append('\n');
        }
        File tmp = null;
        try {
            tmp = File.createTempFile(".artlet-stamp-", ".tmp", dir);
            Files.write(tmp.toPath(), sb.toString().getBytes(java.nio.charset.StandardCharsets.UTF_8));
            tmp.setReadOnly();
            Files.move(tmp.toPath(), new File(dir, STAMP_FILE).toPath(),
                    StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
        } catch (IOException ignored) {
            if (tmp != null) tmp.delete();
        }
    }

    private File directory(String... parts) throws IOException {
        File dir = data;
        for (String part : parts) {
            dir = new File(dir, part);
            if (!dir.mkdir() && !Files.isDirectory(dir.toPath(), LinkOption.NOFOLLOW_LINKS)) {
                throw new IOException("Invalid APK cache directory: " + part);
            }
        }
        return dir;
    }

    // Return true only for a verified cache hit. Validate against the open ZIP,
    // including when an update has preserved the path, size and timestamp.
    private static boolean materialize(ZipFile zip, ZipEntry entry, File file,
                                       boolean executable, byte[] buffer) throws IOException {
        CRC32 crc = new CRC32();
        if (Files.isRegularFile(file.toPath(), LinkOption.NOFOLLOW_LINKS)
                && file.length() == entry.getSize() && (executable ? file.canExecute() : !file.canWrite())) {
            try (InputStream in = new FileInputStream(file)) {
                for (int n; (n = in.read(buffer)) > 0; ) crc.update(buffer, 0, n);
            }
            if (crc.getValue() == entry.getCrc()) return true;
            crc.reset();
        }

        File tmp = File.createTempFile(".artlet-", ".tmp", file.getParentFile());
        try {
            long size = 0;
            try (InputStream in = zip.getInputStream(entry); FileOutputStream out = new FileOutputStream(tmp)) {
                for (int n; (n = in.read(buffer)) > 0; ) {
                    size += n;
                    if (size > entry.getSize()) throw new IOException("Invalid APK entry size");
                    crc.update(buffer, 0, n);
                    out.write(buffer, 0, n);
                }
            }
            if (size != entry.getSize() || crc.getValue() != entry.getCrc()) {
                throw new IOException("Invalid APK entry checksum");
            }
            if (!(executable ? tmp.setExecutable(true, true) : tmp.setReadOnly())) {
                throw new IOException("Cannot set APK cache permissions");
            }
            Files.move(tmp.toPath(), file.toPath(), StandardCopyOption.ATOMIC_MOVE,
                    StandardCopyOption.REPLACE_EXISTING);
            return false;
        } finally {
            tmp.delete();
        }
    }
}
