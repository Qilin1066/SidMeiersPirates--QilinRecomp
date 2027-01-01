package io.github.qilin1066.pirates;

import java.text.Normalizer;
import java.util.Arrays;

// What a keyboard made of its text, as the keys a game without a text field of its own takes, decided without Android.
// A keyboard that predicts words writes the whole word again at each letter, takes some of it back, or puts another in
// its place: the game gets Backspace for what is gone and the characters that are new. An accent typed after its letter
// is one character with it, and what only belongs to the character before it (typed_letters.hpp has the same) is none.
public final class TypedText {
    public interface Keys {
        void back();
        void text(String typed);
    }

    private int[] sent = {};

    // The game has this name already.
    public void begin(CharSequence name) { sent = characters(name); }

    public void now(CharSequence text, Keys keys) {
        int[] now = characters(text);
        int same = 0;
        while (same < now.length && same < sent.length && now[same] == sent[same]) ++same;
        for (int k = sent.length; k > same; --k) keys.back();
        if (now.length > same) keys.text(new String(now, same, now.length - same));
        sent = now;
    }

    private static boolean joinsTheLast(int c) {
        return c >= 0x300 && c <= 0x36F || c >= 0x200B && c <= 0x200F || c >= 0xFE00 && c <= 0xFE0F ||
            c >= 0x1F3FB && c <= 0x1F3FF || c >= 0xE0000;
    }

    private static int[] characters(CharSequence text) {
        int[] all = Normalizer.normalize(text, Normalizer.Form.NFC).codePoints().toArray();
        int count = 0;
        for (int c : all) if (!joinsTheLast(c)) all[count++] = c;
        return Arrays.copyOf(all, count);
    }
}
