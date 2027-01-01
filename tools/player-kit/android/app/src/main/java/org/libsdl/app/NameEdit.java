package org.libsdl.app;

import android.content.Context;
import android.os.SystemClock;
import android.text.Editable;
import android.text.InputType;
import android.text.Selection;
import android.view.KeyCharacterMap;
import android.view.KeyEvent;
import android.view.View;
import android.view.WindowInsets;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;
import android.view.inputmethod.TextAttribute;
import android.widget.RelativeLayout;
import io.github.qilin1066.pirates.TypedText;

// What the system's keyboard types into while the game asks for a name, in the place of SDL's own (SDLDummyEdit, whose
// package this is in). SDL's tells the keyboard nothing of the name that is there, leaves what was deleted in the text it
// keeps, and only guesses whether the keyboard came. This one holds the game's name, gives the game every change of it
// (TypedText), asks for the keyboard until it is there, and says whether it is.
public final class NameEdit extends SDLDummyEdit {
    public interface Game {
        String name();              // the one being typed, as the game has it
        void keyboard(boolean up);  // it came; it went
        void noKeyboard();          // it was asked for and didn't come, and there are no real keys
    }
    private static final int LOOK = 200, WAIT = 1200;  // milliseconds

    private final Game game;
    private final Editable text = Editable.Factory.getInstance().newEditable("");
    private final TypedText typed = new TypedText();
    private final TypedText.Keys keys = new TypedText.Keys() {
        @Override public void back() { SDLInputConnection.nativeGenerateScancodeForUnichar('\b'); }
        // (No simulated key beside it, as SDL's has: the game would see the letter's own key too, which does other things.)
        @Override public void text(String typed) { SDLInputConnection.nativeCommitText(typed, 1); }
    };
    private boolean on, up, came, told;
    private long since;

    private NameEdit(Context context, Game game) {
        super(context);
        this.game = game;
    }

    // Before SDL makes its own, which it does for the first text.
    public static NameEdit install(Context context, Game game) {
        NameEdit edit = new NameEdit(context, game);
        SDLActivity.mTextEdit = edit;
        SDLActivity.mLayout.addView(edit, new RelativeLayout.LayoutParams(0, 0));
        return edit;
    }

    private InputMethodManager keyboards() { return getContext().getSystemService(InputMethodManager.class); }

    // The game asks for a name, or the name became another by itself. SDL shows this view right after.
    public void start() {
        on = true;
        came = told = false;
        since = SystemClock.uptimeMillis();
        put(game.name());
        if (isFocused()) keyboards().restartInput(this);
        removeCallbacks(look);
        postDelayed(look, LOOK);
    }

    public void stop() {
        if (!on) return;
        on = up = false;
        removeCallbacks(look);
        put("");
        keyboards().hideSoftInputFromWindow(getWindowToken(), 0);
        SDLActivity.onNativeScreenKeyboardHidden();
        if (SDLActivity.mSurface != null) SDLActivity.mSurface.requestFocus();
    }

    private void put(String name) {
        text.clear();
        text.clearSpans();
        text.append(name == null ? "" : name);
        Selection.setSelection(text, text.length());
        typed.begin(text);
    }

    // Whether the keyboard is there: nothing tells an app that its player closed it with a swipe or its own key.
    private final Runnable look = new Runnable() {
        @Override public void run() {
            if (!on) return;
            WindowInsets insets = getRootWindowInsets();
            boolean now = insets != null && insets.isVisible(WindowInsets.Type.ime());
            if (now) SDLActivity.onNativeScreenKeyboardShown();
            else SDLActivity.onNativeScreenKeyboardHidden();
            if (now != up || now && !came) game.keyboard(now);
            up = now;
            came |= now;
            if (!came && !told) {
                // (Refused while the view hasn't the system's attention yet.)
                if (SystemClock.uptimeMillis() - since < WAIT) {
                    if (isFocused()) keyboards().showSoftInput(NameEdit.this, 0);
                } else {
                    told = true;
                    if (!TouchPad.realKeys(getContext())) game.noKeyboard();
                }
            }
            postDelayed(this, LOOK);
        }
    };

    private void changed() {
        for (int k = 0; k < text.length(); ++k)
            if (text.charAt(k) == '\n') {  // a keyboard without a Done key
                text.delete(k, text.length());
                typed.now(text, keys);
                done();
                return;
            }
        typed.now(text, keys);
    }

    private static void done() {
        SDLActivity.onNativeKeyDown(KeyEvent.KEYCODE_ENTER);
        SDLActivity.onNativeKeyUp(KeyEvent.KEYCODE_ENTER);
    }

    // The last character gone; false if there was none.
    private boolean shorten() {
        if (text.length() == 0) return false;
        int last = Character.charCount(Character.codePointBefore(text, text.length()));
        text.delete(text.length() - last, text.length());
        return true;
    }

    private final class Typing extends BaseInputConnection {
        Typing() { super(NameEdit.this, true); }

        @Override public Editable getEditable() { return text; }

        private boolean after(boolean did) {
            if (did) changed();
            return did;
        }

        @Override public boolean commitText(CharSequence typed, int cursor) { return after(super.commitText(typed, cursor)); }
        @Override public boolean setComposingText(CharSequence typed, int cursor) { return after(super.setComposingText(typed, cursor)); }
        @Override public boolean deleteSurroundingText(int before, int behind) { return after(super.deleteSurroundingText(before, behind)); }
        @Override public boolean deleteSurroundingTextInCodePoints(int before, int behind) {
            return after(super.deleteSurroundingTextInCodePoints(before, behind));
        }
        @Override public boolean replaceText(int start, int end, CharSequence with, int cursor, TextAttribute how) {
            return after(super.replaceText(start, end, with, cursor, how));
        }

        @Override public boolean performEditorAction(int action) {
            done();
            return true;
        }

        // Some keyboards send keys for these, most for Backspace where they think there is no text.
        @Override public boolean sendKeyEvent(KeyEvent event) {
            int key = event.getKeyCode();
            boolean down = event.getAction() == KeyEvent.ACTION_DOWN;
            if (key == KeyEvent.KEYCODE_DEL) {
                if (down && shorten()) changed();
                else if (down) keys.back();
                return true;
            }
            if (key == KeyEvent.KEYCODE_ENTER || key == KeyEvent.KEYCODE_NUMPAD_ENTER) {
                if (down) done();
                return true;
            }
            int letter = event.getUnicodeChar();
            if (letter >= ' ' && !event.isCtrlPressed()) {
                if (down) commitText(new String(Character.toChars(letter & KeyCharacterMap.COMBINING_ACCENT_MASK)), 1);
                return true;
            }
            return super.sendKeyEvent(event);
        }
    }

    // Real keys go to the game as they are (SDL's onKey, with a letter's text through the connection): Backspace is the
    // one that changes the text here besides.
    @Override public boolean onKey(View view, int key, KeyEvent event) {
        if (on && key == KeyEvent.KEYCODE_DEL && event.getAction() == KeyEvent.ACTION_DOWN && shorten()) typed.begin(text);
        return super.onKey(view, key, event);
    }

    // (SDL's ends the text at Back's way through here. The keyboard is looked at instead.)
    @Override public boolean onKeyPreIme(int key, KeyEvent event) { return false; }

    @Override public InputConnection onCreateInputConnection(EditorInfo info) {
        ic = new Typing();
        info.inputType = input_type | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS;
        info.imeOptions = EditorInfo.IME_ACTION_DONE | EditorInfo.IME_FLAG_NO_EXTRACT_UI | EditorInfo.IME_FLAG_NO_FULLSCREEN;
        info.initialSelStart = Selection.getSelectionStart(text);
        info.initialSelEnd = Selection.getSelectionEnd(text);
        info.setInitialSurroundingText(text);
        return ic;
    }
}
