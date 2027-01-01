package io.github.qilin1066.pirates;

import java.util.ArrayList;
import java.util.List;

// The fingers that land beside the on-screen controls while another holds one: Android gives them all to the view that
// has the first, and the game's own view under it never heard of them. Handed on to the game here, decided without
// Android. Places are in the view's pixels.
final class Beside {
    static final int DOWN = 0, UP = 1, MOVE = 2, CANCEL = 3;  // MotionEvent's
    static final int TAP_MS = 250;  // as the game has it (TouchControls::kTapMs)

    interface Game { void touch(int finger, int action, float x, float y); }

    private static final class Finger {
        final int id;
        float x, y;
        Finger(int id, float x, float y) { this.id = id; this.x = x; this.y = y; }
    }

    private final Game game;
    private final List<Finger> fingers = new ArrayList<>();

    Beside(Game game) { this.game = game; }

    void down(int id, float x, float y) {
        up(id, x, y);
        fingers.add(new Finger(id, x, y));
        game.touch(id, DOWN, x, y);
    }

    void move(int id, float x, float y) {
        for (Finger finger : fingers) {
            if (finger.id != id || finger.x == x && finger.y == y) continue;
            finger.x = x;
            finger.y = y;
            game.touch(id, MOVE, x, y);
        }
    }

    void up(int id, float x, float y) {
        if (fingers.removeIf(finger -> finger.id == id)) game.touch(id, UP, x, y);
    }

    // The controls went, or the system took the touch.
    void cancel() {
        for (Finger finger : fingers) game.touch(finger.id, CANCEL, finger.x, finger.y);
        fingers.clear();
    }

    // A stick that comes to the thumb takes the touches beside it: one that only tapped there meant the picture.
    void stickLifted(int id, long milliseconds, boolean moved, float x, float y) {
        if (moved || milliseconds > TAP_MS) return;
        down(id, x, y);
        up(id, x, y);
    }
}
