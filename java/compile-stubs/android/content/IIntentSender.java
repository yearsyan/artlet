package android.content;

import android.os.Binder;
import android.os.Bundle;
import android.os.IBinder;
import android.os.IInterface;
import android.os.RemoteException;

// Compile against the API 37 Binder type. The runtime supplies its Stub and parcel codec.
public interface IIntentSender extends IInterface {
    void send(int code, Intent intent, String resolvedType, IBinder allowlistToken,
              IIntentReceiver finished, String permission, Bundle options) throws RemoteException;

    abstract class Stub extends Binder implements IIntentSender {
        @Override public IBinder asBinder() { return this; }
    }
}
