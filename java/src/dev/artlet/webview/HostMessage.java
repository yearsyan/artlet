package dev.artlet.webview;

import android.webkit.WebMessage;
import android.webkit.WebMessagePort;

/** Both the SDK string API and the AndroidX binary API use the same endpoints. */
final class HostMessage {
    final String text;
    final byte[] bytes;
    final HostMessagePort[] ports;

    HostMessage(String text, byte[] bytes, HostMessagePort[] ports) {
        this.text = text;
        this.bytes = bytes;
        this.ports = ports;
    }

    void discard() {
        for (HostMessagePort port : ports) port.close();
    }

    static HostMessage from(WebMessage message) {
        WebMessagePort[] input = message.getPorts();
        HostMessagePort[] ports = new HostMessagePort[input == null ? 0 : input.length];
        for (int i = 0; i < ports.length; ++i) ports[i] = HostMessagePort.require(input[i]);
        return new HostMessage(message.getData(), null, ports);
    }
}
