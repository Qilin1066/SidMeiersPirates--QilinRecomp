package io.github.qilin1066.pirates;

import java.io.IOException;
import java.io.InputStream;
import java.util.List;

// Where the game is copied from: a folder the player chose (DocumentTree), a .zip (ZipTree) or a folder the app reads by
// itself (FileTree).
interface DiscSource {
    final class Entry {
        final String path;   // from the game folder's top, with '/'; a folder comes before what it holds
        final long size;     // -1 when the source doesn't say
        final long time;     // when it was last written, by the source's own count; 0: it doesn't say
        final boolean folder;
        final Object place;  // the source's own: where to read it

        Entry(String path, long size, long time, boolean folder, Object place) {
            this.path = path;
            this.size = size;
            this.time = time;
            this.folder = folder;
            this.place = place;
        }
    }

    List<Entry> entries() throws IOException;

    InputStream open(Entry file) throws IOException;
}
