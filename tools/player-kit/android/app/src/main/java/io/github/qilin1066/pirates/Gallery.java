package io.github.qilin1066.pirates;

import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.net.Uri;
import android.os.Environment;
import android.os.FileObserver;
import android.provider.MediaStore;
import android.util.Log;
import java.io.File;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.file.Files;
import java.util.HashSet;
import java.util.Set;

// The screenshots taken in the game, put among the phone's pictures as they are written: in the app's own folder no
// gallery shows them and no chat can send them. On FileObserver's own thread.
final class Gallery extends FileObserver {
    private final Context app;
    private final File folder;
    private final Set<String> had = new HashSet<>();

    private Gallery(Context app, File folder) {
        super(folder, CLOSE_WRITE | MOVED_TO);
        this.app = app;
        this.folder = folder;
    }

    // Watches for as long as what it returns is kept.
    static Gallery watch(Context context) {
        File folder = new File(Saves.dataFolder(context), "screenshots");
        folder.mkdirs();
        Gallery gallery = new Gallery(context.getApplicationContext(), folder);
        gallery.startWatching();
        return gallery;
    }

    @Override public void onEvent(int event, String name) {
        if (name == null || !name.endsWith(".png") || !had.add(name)) return;
        ContentResolver resolver = app.getContentResolver();
        ContentValues about = new ContentValues();
        about.put(MediaStore.Images.Media.DISPLAY_NAME, name);
        about.put(MediaStore.Images.Media.MIME_TYPE, "image/png");
        about.put(MediaStore.Images.Media.RELATIVE_PATH, Environment.DIRECTORY_PICTURES + "/" + app.getString(R.string.app_name));
        about.put(MediaStore.Images.Media.IS_PENDING, 1);
        Uri picture = null;
        try {
            picture = resolver.insert(MediaStore.Images.Media.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY), about);
            if (picture == null) return;
            try (OutputStream output = resolver.openOutputStream(picture)) {
                if (output == null) throw new IOException("nothing can be written there");
                Files.copy(new File(folder, name).toPath(), output);
            }
            about.clear();
            about.put(MediaStore.Images.Media.IS_PENDING, 0);
            resolver.update(picture, about, null, null);
        } catch (IOException | RuntimeException e) {  // (the one in the app's folder is there all the same)
            Log.w("QilinGame", "Cannot put a screenshot among the pictures", e);
            if (picture != null) try {
                resolver.delete(picture, null, null);
            } catch (RuntimeException gone) {
                // Nothing more to do.
            }
        }
    }
}
