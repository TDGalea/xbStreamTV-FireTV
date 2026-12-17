package uk.co.tdgalea.xbstreamtv;

import android.graphics.PixelFormat;
import android.os.Bundle;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.ViewGroup;
import android.view.WindowManager;

import org.libsdl.app.SDLActivity;

// SDL's activity, plus a video SurfaceView underneath SDL's (now translucent) surface. The native
// side decodes the stream into the video surface with MediaCodec and draws the UI over it with SDL.
public class MainActivity extends SDLActivity implements SurfaceHolder.Callback {
    private static native void nativeSetVideoSurface(android.view.Surface surface);

    @Override
    protected String[] getLibraries() {
        return new String[] {"SDL2", "main"};
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (mBrokenLibraries) return;
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        SurfaceView video = new SurfaceView(this);
        video.getHolder().addCallback(this);
        mLayout.addView(video, 0, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        // SDL's surface sits above the video and is transparent while streaming.
        mSurface.setZOrderMediaOverlay(true);
        mSurface.getHolder().setFormat(PixelFormat.TRANSLUCENT);
    }

    // The Fire TV remote reports itself as a gamepad, so SDL would turn Back and Menu into the
    // controller's View and Start. Keys from devices without sticks go to SDL as keyboard keys
    // instead; real controllers (with sticks) stay gamepads. System keys keep their usual jobs.
    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        InputDevice dev = event.getDevice();
        int key = event.getKeyCode();
        boolean system = key == KeyEvent.KEYCODE_HOME || key == KeyEvent.KEYCODE_VOLUME_UP
                || key == KeyEvent.KEYCODE_VOLUME_DOWN || key == KeyEvent.KEYCODE_VOLUME_MUTE
                || key == KeyEvent.KEYCODE_SEARCH || key == KeyEvent.KEYCODE_POWER;
        if (!mBrokenLibraries && dev != null && !system
                && (dev.getSources() & InputDevice.SOURCE_JOYSTICK) != InputDevice.SOURCE_JOYSTICK) {
            if (event.getAction() == KeyEvent.ACTION_DOWN) onNativeKeyDown(key);
            else if (event.getAction() == KeyEvent.ACTION_UP) onNativeKeyUp(key);
            return true;
        }
        return super.dispatchKeyEvent(event);
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        nativeSetVideoSurface(holder.getSurface());
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {}

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        nativeSetVideoSurface(null);
    }
}
