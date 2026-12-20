package dev.artlet.window;

import android.content.Context;
import android.util.AttributeSet;
import android.view.LayoutInflater;
import android.view.View;

/**
 * Host LayoutInflater subclass supporting standard Android widget/view prefixes as well as
 * custom app View classes inflated from APK XML layouts.
 */
public final class HostLayoutInflater extends LayoutInflater {
    private static final String[] CLASS_PREFIX_LIST = {
        "android.widget.",
        "android.webkit.",
        "android.app.",
        "android.view."
    };

    public HostLayoutInflater(Context context) {
        super(context);
    }

    private HostLayoutInflater(LayoutInflater original, Context newContext) {
        super(original, newContext);
    }

    @Override
    protected View onCreateView(String name, AttributeSet attrs) throws ClassNotFoundException {
        for (String prefix : CLASS_PREFIX_LIST) {
            try {
                View view = createView(name, prefix, attrs);
                if (view != null) {
                    return view;
                }
            } catch (ClassNotFoundException ignored) {
                // Try next standard Android package prefix.
            }
        }
        return super.onCreateView(name, attrs);
    }

    @Override
    public LayoutInflater cloneInContext(Context newContext) {
        return new HostLayoutInflater(this, newContext);
    }
}
