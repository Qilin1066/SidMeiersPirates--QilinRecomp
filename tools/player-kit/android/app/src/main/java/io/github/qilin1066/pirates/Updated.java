package io.github.qilin1066.pirates;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;

// The app has just been updated: the game it built is brought up to date by itself, as it is when its copy is new, so
// that it is there to play when the player comes back. Not with a low battery, nor while the old one is played.
public final class Updated extends BroadcastReceiver {
    @Override public void onReceive(Context context, Intent intent) {
        if (!Intent.ACTION_MY_PACKAGE_REPLACED.equals(intent.getAction()) || Job.current() != null) return;
        if (DeviceBuild.state(context) != DeviceBuild.State.UPDATED || LauncherActivity.lowCharge(context) > 0 || Saves.gameRuns(context)) return;
        LauncherActivity.build(context);
    }
}
