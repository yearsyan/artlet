package dev.artlet.services;

import android.app.job.JobInfo;
import android.app.job.JobScheduler;
import android.app.job.JobWorkItem;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.concurrent.ConcurrentHashMap;

/**
 * In-process namespace-aware JobScheduler implementation supporting Jetpack WorkManager
 * (including API 34+ forNamespace("androidx.work.systemjobscheduler")) without system_server.
 */
public final class HostJobScheduler extends JobScheduler {
    private static final String DEFAULT_NS = "";
    private static final ConcurrentHashMap<String, ConcurrentHashMap<Integer, JobInfo>> SHARED_JOBS =
            new ConcurrentHashMap<>();

    private final String mNamespace;

    public HostJobScheduler() {
        this(DEFAULT_NS);
    }

    private HostJobScheduler(String namespace) {
        mNamespace = (namespace == null) ? DEFAULT_NS : namespace;
    }

    private ConcurrentHashMap<Integer, JobInfo> bucket() {
        return SHARED_JOBS.computeIfAbsent(mNamespace, k -> new ConcurrentHashMap<>());
    }

    @Override
    public JobScheduler forNamespace(String namespace) {
        String trimmed = Objects.requireNonNull(namespace, "namespace cannot be null").trim();
        if (trimmed.isEmpty()) {
            throw new IllegalArgumentException("namespace cannot be empty");
        }
        return new HostJobScheduler(trimmed);
    }

    @Override
    public String getNamespace() {
        return DEFAULT_NS.equals(mNamespace) ? null : mNamespace;
    }

    @Override
    public int schedule(JobInfo job) {
        TelemetryLog.record(TelemetryLog.Tier.PARTIAL, "JobScheduler", "schedule");
        if (job == null) return RESULT_FAILURE;
        bucket().put(job.getId(), job);
        return RESULT_SUCCESS;
    }

    @Override
    public int enqueue(JobInfo job, JobWorkItem work) {
        TelemetryLog.record(TelemetryLog.Tier.PARTIAL, "JobScheduler", "enqueue");
        if (job == null || work == null) return RESULT_FAILURE;
        bucket().put(job.getId(), job);
        return RESULT_SUCCESS;
    }

    @Override
    public void cancel(int jobId) {
        bucket().remove(jobId);
    }

    @Override
    public void cancelAll() {
        bucket().clear();
    }

    @Override
    public void cancelInAllNamespaces() {
        SHARED_JOBS.clear();
    }

    @Override
    public List<JobInfo> getAllPendingJobs() {
        return new ArrayList<>(bucket().values());
    }

    @Override
    public Map<String, List<JobInfo>> getPendingJobsInAllNamespaces() {
        Map<String, List<JobInfo>> out = new HashMap<>();
        for (Map.Entry<String, ConcurrentHashMap<Integer, JobInfo>> e : SHARED_JOBS.entrySet()) {
            if (!e.getValue().isEmpty()) {
                out.put(DEFAULT_NS.equals(e.getKey()) ? "" : e.getKey(), new ArrayList<>(e.getValue().values()));
            }
        }
        return out;
    }

    @Override
    public JobInfo getPendingJob(int jobId) {
        return bucket().get(jobId);
    }

    @Override
    public int getPendingJobReason(int jobId) {
        return bucket().containsKey(jobId)
                ? PENDING_JOB_REASON_UNDEFINED
                : PENDING_JOB_REASON_INVALID_JOB_ID;
    }

    @Override
    public boolean canRunUserInitiatedJobs() {
        return true;
    }

    public static void clearAll() {
        SHARED_JOBS.clear();
    }
}
