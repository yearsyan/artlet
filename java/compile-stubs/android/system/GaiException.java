package android.system;

public final class GaiException extends RuntimeException {
    public final int error;

    public GaiException(String functionName, int error) {
        this.error = error;
    }
}
