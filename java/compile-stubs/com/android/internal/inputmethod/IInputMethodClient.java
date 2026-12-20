package com.android.internal.inputmethod;

import android.os.IInterface;
import android.os.RemoteException;

// API 37 compile-only callback surface.
public interface IInputMethodClient extends IInterface {
    void setActive(boolean active, boolean fullscreen) throws RemoteException;
    void onStartInputResult(InputBindResult result, int sequence) throws RemoteException;
}
