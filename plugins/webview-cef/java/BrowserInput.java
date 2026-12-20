package dev.artlet.cef;

import android.text.InputType;
import android.view.KeyEvent;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.webkit.WebView;

/** Chromium owns the editable buffer and selection, including password fields. */
final class BrowserInput extends BaseInputConnection {
    private final Channel channel;
    private final WebView view;
    private String type = "";

    BrowserInput(WebView view, Channel channel) {
        super(view, false);
        this.view = view;
        this.channel = channel;
    }

    boolean editable() { return !type.isEmpty(); }

    void focus(String field) {
        type = field;
        if (editable()) {
            view.setFocusableInTouchMode(true);
            view.requestFocus();
        }
    }

    BrowserInput connect(EditorInfo info) {
        if (!editable()) return null;
        info.imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI | EditorInfo.IME_ACTION_DONE;
        switch (type) {
            case "tel": info.inputType = InputType.TYPE_CLASS_PHONE; break;
            case "number": info.inputType = InputType.TYPE_CLASS_NUMBER; break;
            case "password":
                info.inputType = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_PASSWORD;
                info.imeOptions |= EditorInfo.IME_FLAG_NO_PERSONALIZED_LEARNING;
                break;
            case "email":
                info.inputType = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_EMAIL_ADDRESS;
                break;
            default: info.inputType = InputType.TYPE_CLASS_TEXT;
        }
        return this;
    }

    @Override public boolean commitText(CharSequence text, int cursor) {
        if (!editable() || text == null) return false;
        channel.post('i', text.toString());
        return true;
    }

    @Override public boolean setComposingText(CharSequence text, int cursor) {
        if (!editable()) return false;
        channel.post('m', text == null ? "" : text.toString());
        return true;
    }

    @Override public boolean finishComposingText() {
        if (!editable()) return false;
        channel.post('e');
        return true;
    }

    @Override public boolean deleteSurroundingText(int before, int after) {
        if (!editable() || before < 0 || after < 0 || (long) before + after > 64) return false;
        for (int i = 0; i < before; ++i) press(8);
        for (int i = 0; i < after; ++i) press(46);
        return true;
    }

    @Override public boolean deleteSurroundingTextInCodePoints(int before, int after) {
        return deleteSurroundingText(before, after);
    }

    @Override public boolean performEditorAction(int action) {
        if (!editable()) return false;
        press(action == EditorInfo.IME_ACTION_NEXT ? 9 : 13);
        return true;
    }

    private void press(int vk) {
        channel.post('k', vk, 0, 0);
        channel.post('k', vk, 1, 0);
    }

    @Override public boolean sendKeyEvent(KeyEvent event) {
        if (event.getAction() == KeyEvent.ACTION_MULTIPLE) return commitText(event.getCharacters(), 1);
        int vk;
        switch (event.getKeyCode()) {
            case KeyEvent.KEYCODE_DEL: vk = 8; break;
            case KeyEvent.KEYCODE_TAB: vk = 9; break;
            case KeyEvent.KEYCODE_ENTER:
            case KeyEvent.KEYCODE_NUMPAD_ENTER: vk = 13; break;
            case KeyEvent.KEYCODE_ESCAPE: vk = 27; break;
            case KeyEvent.KEYCODE_PAGE_UP: vk = 33; break;
            case KeyEvent.KEYCODE_PAGE_DOWN: vk = 34; break;
            case KeyEvent.KEYCODE_MOVE_END: vk = 35; break;
            case KeyEvent.KEYCODE_MOVE_HOME: vk = 36; break;
            case KeyEvent.KEYCODE_DPAD_LEFT: vk = 37; break;
            case KeyEvent.KEYCODE_DPAD_UP: vk = 38; break;
            case KeyEvent.KEYCODE_DPAD_RIGHT: vk = 39; break;
            case KeyEvent.KEYCODE_DPAD_DOWN: vk = 40; break;
            case KeyEvent.KEYCODE_FORWARD_DEL: vk = 46; break;
            case KeyEvent.KEYCODE_A:
                if (!editable() || (!event.isCtrlPressed() && !event.isMetaPressed())) return false;
                if (event.getAction() == KeyEvent.ACTION_DOWN) channel.post('a');
                return true;
            default: return false; // SDL delivers printable characters through commitText.
        }
        if (!editable() && vk != 9 && vk != 33 && vk != 34) return false;
        int mods = (event.isShiftPressed() ? 1 : 0) | (event.isCtrlPressed() ? 2 : 0)
                | (event.isAltPressed() ? 4 : 0) | (event.isMetaPressed() ? 8 : 0);
        channel.post('k', vk, event.getAction() == KeyEvent.ACTION_UP ? 1 : 0, mods);
        return true;
    }
}
