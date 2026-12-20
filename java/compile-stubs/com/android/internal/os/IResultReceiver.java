package com.android.internal.os;

import android.os.Bundle;
import android.os.IInterface;
import android.os.RemoteException;

public interface IResultReceiver extends IInterface {
    void send(int resultCode, Bundle extras) throws RemoteException;
}
