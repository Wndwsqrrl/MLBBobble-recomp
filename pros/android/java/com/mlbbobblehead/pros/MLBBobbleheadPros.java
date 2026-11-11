package com.mlbbobblehead.pros;

import android.os.Bundle;
import android.util.Log;
import android.view.WindowManager;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.LinkedHashMap;
import java.util.Map;

import org.libsdl.app.SDLActivity;

/**
 * Hosts the recompiled MLB Bobblehead Pros. SDLActivity loads libmain.so and
 * runs its SDL_main on a game thread; this class only says which libraries to
 * load and what command line to pass.
 *
 * The game files are not in the APK. Copy your own extracted game into the
 * app's external files folder (no storage permission needed):
 *
 *   Android/data/com.mlbbobblehead.pros/files/game/default.xex
 *   Android/data/com.mlbbobblehead.pros/files/game/data/...
 *
 * Saves go to files/user and the log to files/logs/bobbleheadpros.log.
 * Optional files/args.txt adds or overrides runtime flags, one per line
 * (e.g. --log_level=debug); lines starting with # are ignored.
 */
public class MLBBobbleheadPros extends SDLActivity {
    private static final String TAG = "BobbleheadPros";

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        // A ballgame shouldn't dim the screen between pitches.
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
    }

    @Override
    protected String[] getLibraries() {
        // libmain.so depends on the ReXGlue runtime libraries, so the system
        // linker loads them first; the Xenos GPU plugin is opened by the runtime.
        return new String[] { "main" };
    }

    @Override
    protected String[] getArguments() {
        File base = getExternalFilesDir(null);
        File logs = new File(base, "logs");
        File user = new File(base, "user");
        logs.mkdirs();
        user.mkdirs();

        // Keyed by flag name so args.txt can override a default (the runtime's
        // parser rejects the same flag twice).
        Map<String, String> flags = new LinkedHashMap<>();
        put(flags, "--game_data_root=" + new File(base, "game").getAbsolutePath());
        put(flags, "--user_data_root=" + user.getAbsolutePath());
        put(flags, "--log_file=" + new File(logs, "bobbleheadpros.log").getAbsolutePath());
        put(flags, "--gpu_plugin=xenos");
        put(flags, "--license_mask=1");  // full game rather than the XBLA trial, as on the PC
        // Adreno drivers report performance hints (VKDBGUTILWARN003) through the
        // Vulkan debug channel thousands of times a second; logging them slows the game.
        put(flags, "--vulkan_log_debug_messages=false");
        // Mobile GPUs have no fragment shader interlock, so render targets are emulated as
        // host render targets, which hand EDRAM ranges between targets using each draw's
        // estimated extent. Pros' depth/stencil-only passes at EDRAM base 0 have no viewport,
        // so without running their vertex shaders on the CPU the estimate is the whole
        // target and they "take over" the title's color tiles; the color resolve then copies
        // the depth buffer and the title screen is black. (Same on PC with the rtv path.)
        put(flags, "--execute_unclipped_draw_vs_on_cpu=true");

        File extra = new File(base, "args.txt");
        if (extra.isFile()) {
            try {
                for (String line : Files.readAllLines(extra.toPath(), StandardCharsets.UTF_8)) {
                    line = line.trim();
                    if (line.startsWith("--")) {
                        put(flags, line);
                    }
                }
            } catch (Exception e) {
                Log.w(TAG, "could not read " + extra + ": " + e);
            }
        }
        String[] args = flags.values().toArray(new String[0]);
        Log.i(TAG, "arguments: " + String.join(" ", args));
        return args;
    }

    private static void put(Map<String, String> flags, String arg) {
        int eq = arg.indexOf('=');
        flags.put(eq < 0 ? arg : arg.substring(0, eq), arg);
    }
}
