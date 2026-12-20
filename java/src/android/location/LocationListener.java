package android.location;

import android.os.Bundle;
import java.util.List;

/** Public listener API for host framework packs built without location services. */
public interface LocationListener {
    void onLocationChanged(Location location);
    default void onLocationChanged(List<Location> locations) {
        for (Location location : locations) onLocationChanged(location);
    }
    default void onFlushComplete(int requestCode) {}
    @Deprecated default void onStatusChanged(String provider, int status, Bundle extras) {}
    default void onProviderEnabled(String provider) {}
    default void onProviderDisabled(String provider) {}
}
