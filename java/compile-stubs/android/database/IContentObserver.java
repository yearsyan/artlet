package android.database;

import android.net.Uri;
import android.os.IInterface;
import android.os.RemoteException;

// Compile-only subset. The framework owns ContentObserver.Transport and its Handler.
public interface IContentObserver extends IInterface {
    void onChangeEtc(boolean selfChange, Uri[] uris, int flags, int userId) throws RemoteException;
}
