package io.github.qilin1066.pirates;

import android.content.Context;
import java.io.File;
import java.io.IOException;
import java.nio.file.Path;
import java.util.List;
import org.json.JSONException;
import org.json.JSONObject;

final class DeviceRecipe {
    private static final String CHECK = "Game check";

    private DeviceRecipe() {}

    static File input(Context context) { return LauncherActivity.gameFolder(context); }
    static File identityFile(Context context) { return new File(input(context), DocumentTree.BOOT); }
    static List<String> compilerFlags() { return List.of(); }

    static void checkDisc(Context context, Path work, File disc) throws IOException, InterruptedException {
        try {
            DeviceBuild.runAgain(context, work, CHECK, List.of(DeviceBuild.tool(context, "qilin_lift").getPath(),
                "identify", disc.getPath(), "--json", "--build", "Sid Meier's Pirates! (GOG)"), () -> {});
        } catch (IOException e) {
            String said = answer(context);
            throw said.isEmpty() ? e : new IOException(inWords(context, said), e);
        }
    }

    // The check's answer (recomp/src/identify.cpp) in the player's language; what isn't known here stays English.
    private static String inWords(Context context, String said) {
        String missing = "The game's folder is incomplete: ", other = " isn't the one ";
        if (said.startsWith("This is the Steam release")) return context.getString(R.string.release_steam);
        if (said.startsWith("This is a disc release")) return context.getString(R.string.release_disc);
        if (said.startsWith("This is another release")) return context.getString(R.string.release_other);
        if (said.startsWith(missing) && said.endsWith(" is missing."))
            return context.getString(R.string.release_part_missing, said.substring(missing.length(), said.length() - " is missing.".length()));
        if (said.contains(other)) return context.getString(R.string.release_part_other, said.substring(0, said.indexOf(other)));
        return said;
    }

    // What the check said of the game's folder (another release, a part of it missing): the
    // message of its JSON answer, the log's last; empty when it gave none.
    private static String answer(Context context) throws IOException {
        List<String> lines = DeviceBuild.readLog(context);
        for (int i = lines.size() - 1; i >= 0 && !lines.get(i).equals(CHECK); --i) {  // (not an earlier check's)
            if (!lines.get(i).startsWith("{")) continue;
            try {
                return new JSONObject(lines.get(i)).optString("message");
            } catch (JSONException e) {
                return "";
            }
        }
        return "";
    }

    static void generate(Context context, File disc, Path kit, Path stage, Path output)
            throws IOException, InterruptedException {
        DeviceBuild.runAgain(context, stage, "Game recompiler", List.of(DeviceBuild.tool(context, "qilin_lift").getPath(),
            "lift", disc.getPath(), "--out", output.toString()), () -> DeviceBuild.emptyFolder(output));
    }
}
