package tech.mcclain.knid;

import org.libsdl.app.SDLActivity;

// SDL's activity runs the game in libmain.so, which has SDL linked in statically.
public class KnidActivity extends SDLActivity {
    @Override
    protected String[] getLibraries() {
        return new String[] { "main" };
    }
}
