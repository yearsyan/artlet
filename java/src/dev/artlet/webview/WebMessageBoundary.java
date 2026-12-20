package dev.artlet.webview;

import android.net.Uri;
import android.os.Handler;
import android.webkit.WebView;

import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.Arrays;
import java.util.concurrent.Callable;

/** AndroidX owns the support-lib interfaces. Resolve callbacks in the APK's class loader. */
public final class WebMessageBoundary {
    private WebMessageBoundary() {}

    private static Object call(InvocationHandler target, String type, String name,
                               Class<?>[] parameters, Object... args) {
        try {
            Class<?> api = Class.forName("org.chromium.support_lib_boundary." + type + "BoundaryInterface",
                    false, target.getClass().getClassLoader());
            return target.invoke(null, api.getMethod(name, parameters), args);
        } catch (RuntimeException | Error error) {
            throw error;
        } catch (Throwable failure) {
            throw new IllegalStateException("AndroidX WebKit callback " + name, failure);
        }
    }

    private static Object get(InvocationHandler target, String type, String name) {
        return call(target, type, name, new Class<?>[0]);
    }

    public static InvocationHandler provider(WebView view) throws ReflectiveOperationException {
        Object proxy = WebView.class.getMethod("getWebViewProvider").invoke(view);
        HostWebViewProvider provider = (HostWebViewProvider) Proxy.getInvocationHandler(proxy);
        WebMessageRouter router = provider.messaging();
        return (object, method, args) -> {
            switch (method.getName()) {
                case "createWebMessageChannel": return wrap(HostMessagePort.pair());
                case "postMessageToMainFrame":
                    router.post(read((InvocationHandler) args[0]), (Uri) args[1]);
                    return null;
                case "getJavaScriptWorld": return router.world((String) args[0]);
                case "addWebMessageListener":
                    InvocationHandler listener = (InvocationHandler) args[2];
                    router.addListener((String) args[0], (String[]) args[1],
                            args.length > 3 ? router.world((String) args[3]) : 0,
                            (owner, message, origin, main, reply) -> call(listener, "WebMessageListener",
                                    "onPostMessage", new Class<?>[]{WebView.class, InvocationHandler.class,
                                            Uri.class, boolean.class, InvocationHandler.class},
                                    owner, wrap(message), origin, main, replyProxy(reply)));
                    return null;
                case "removeWebMessageListener":
                    router.removeListener((String) args[0], args.length > 1 ? router.world((String) args[1]) : 0);
                    return null;
                case "addDocumentStartJavaScript":
                case "addJavaScriptOnEvent":
                    Runnable remove = router.addScript((String) args[0], (String[]) args[1],
                            args.length > 3 ? router.world((String) args[3]) : 0,
                            args.length > 2 ? (int) args[2] : 0);
                    return (InvocationHandler) (script, op, values) -> {
                        if (!"remove".equals(op.getName())) throw new UnsupportedOperationException(op.getName());
                        remove.run();
                        return null;
                    };
                default: throw new UnsupportedOperationException(method.getName());
            }
        };
    }

    public static Object convertPort(Object value) {
        if (value instanceof Port) return ((Port) value).port;
        return new Port(HostMessagePort.require(value));
    }

    private static final class Port implements InvocationHandler {
        final HostMessagePort port;
        Port(HostMessagePort port) { this.port = port; }

        @Override public Object invoke(Object proxy, Method method, Object[] args) {
            switch (method.getName()) {
                case "postMessage": port.post(read((InvocationHandler) args[0])); break;
                case "close": port.close(); break;
                case "setWebMessageCallback":
                    InvocationHandler callback = (InvocationHandler) args[0];
                    Handler handler = args.length == 2 ? (Handler) args[1] : null;
                    port.listen(handler, message -> call(callback, "WebMessageCallback", "onMessage",
                            new Class<?>[]{InvocationHandler.class, InvocationHandler.class},
                            this, wrap(message)), null);
                    break;
                default: throw new UnsupportedOperationException(method.getName());
            }
            return null;
        }
    }

    private static InvocationHandler[] wrap(HostMessagePort[] ports) {
        InvocationHandler[] result = new InvocationHandler[ports.length];
        for (int i = 0; i < ports.length; ++i) result[i] = new Port(ports[i]);
        return result;
    }

    private static InvocationHandler wrap(HostMessage message) {
        return (proxy, method, args) -> {
            switch (method.getName()) {
                case "getSupportedFeatures": return new String[]{"WEB_MESSAGE_ARRAY_BUFFER"};
                case "getData": return message.text;
                case "getPorts": return wrap(message.ports);
                case "getMessagePayload":
                    return (InvocationHandler) (payload, op, values) -> {
                        switch (op.getName()) {
                            case "getType": return message.bytes == null ? 0 : 1;
                            case "getAsString": return message.text;
                            case "getAsArrayBuffer": return message.bytes;
                            case "getSupportedFeatures": return new String[0];
                            default: throw new UnsupportedOperationException(op.getName());
                        }
                    };
                default: throw new UnsupportedOperationException(method.getName());
            }
        };
    }

    private static HostMessage read(InvocationHandler message) {
        InvocationHandler[] raw = (InvocationHandler[]) get(message, "WebMessage", "getPorts");
        HostMessagePort[] ports = new HostMessagePort[raw == null ? 0 : raw.length];
        for (int i = 0; i < ports.length; i++) {
            if (!(raw[i] instanceof Port)) throw new IllegalArgumentException("Invalid AndroidX port");
            ports[i] = ((Port) raw[i]).port;
        }
        String[] features = (String[]) get(message, "WebMessage", "getSupportedFeatures");
        if (Arrays.asList(features).contains("WEB_MESSAGE_ARRAY_BUFFER")) {
            return payload((InvocationHandler) get(message, "WebMessage", "getMessagePayload"), ports);
        }
        return new HostMessage((String) get(message, "WebMessage", "getData"), null, ports);
    }

    private static HostMessage payload(InvocationHandler payload, HostMessagePort[] ports) {
        switch ((int) get(payload, "WebMessagePayload", "getType")) {
            case 0:
                return new HostMessage((String) get(payload, "WebMessagePayload", "getAsString"), null, ports);
            case 1:
                byte[] bytes = (byte[]) get(payload, "WebMessagePayload", "getAsArrayBuffer");
                return new HostMessage(null, bytes.clone(), ports);
            default: throw new IllegalArgumentException("Unsupported WebMessage payload");
        }
    }

    private static InvocationHandler replyProxy(WebMessageRouter.Reply reply) {
        return (proxy, method, args) -> {
            switch (method.getName()) {
                case "getOrCreatePeer":
                    if (reply.peer == null) reply.peer = ((Callable<?>) args[0]).call();
                    return reply.peer;
                case "postMessage":
                    if (reply.send != null) {
                        reply.send.accept(new HostMessage((String) args[0], null, new HostMessagePort[0]));
                    }
                    return null;
                case "executeJavaScript":
                    InvocationHandler receiver = (InvocationHandler) args[1];
                    WebMessageRouter.Outcome result = receiver == null ? null : (error, value) -> {
                        if (error < 0) {
                            call(receiver, "ExecuteJavaScriptCallback", "onSuccess", new Class<?>[]{String.class}, value);
                        } else {
                            call(receiver, "ExecuteJavaScriptCallback", "onFailure",
                                    new Class<?>[]{int.class, String.class}, error, value);
                        }
                    };
                    reply.evaluate((String) args[0], result);
                    return null;
                case "postMessageWithPayload":
                    if (reply.send != null) {
                        reply.send.accept(payload((InvocationHandler) args[0], new HostMessagePort[0]));
                    }
                    return null;
                default: throw new UnsupportedOperationException(method.getName());
            }
        };
    }
}
