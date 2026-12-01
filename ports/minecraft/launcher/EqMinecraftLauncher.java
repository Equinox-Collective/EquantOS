import java.io.File;
import java.io.FileWriter;
import java.io.PrintWriter;
import net.minecraft.client.Minecraft;

public class EqMinecraftLauncher extends Minecraft {

    public EqMinecraftLauncher(int width, int height) {
        super(null, null, null, width, height, false);
    }

    @Override
    public void a(oq err) {
        System.err.println("[EquantMC] Crash report: " + err);
        try {
            java.lang.reflect.Field[] fs = oq.class.getDeclaredFields();
            for (int i = 0; i < fs.length; i++) {
                fs[i].setAccessible(true);
                Object v = fs[i].get(err);
                if (v instanceof Throwable) {
                    ((Throwable) v).printStackTrace(System.err);
                } else if (v != null) {
                    System.err.println("  " + fs[i].getName() + " = " + v);
                }
            }
        } catch (Throwable ignored) {}
    }

    private static void writeOptimizedOptions(File mcDir) {
        if (!mcDir.exists()) mcDir.mkdirs();
        File opts = new File(mcDir, "options.txt");
        if (opts.exists()) return;
        try {
            PrintWriter pw = new PrintWriter(new FileWriter(opts));
            pw.println("music:0.0");
            pw.println("sound:0.5");
            pw.println("invertYMouse:false");
            pw.println("mouseSensitivity:0.5");
            pw.println("fov:0.0");
            pw.println("gamma:0.5");
            pw.println("viewDistance:3");
            pw.println("guiScale:0");
            pw.println("particles:2");
            pw.println("bobView:true");
            pw.println("anaglyph3d:false");
            pw.println("advancedOpengl:false");
            pw.println("fpsLimit:1");
            pw.println("difficulty:2");
            pw.println("fancyGraphics:false");
            pw.println("ao:false");
            pw.println("clouds:false");
            pw.println("skin:Default");
            pw.close();
            System.out.println("[EquantMC] Wrote optimized options.txt to " + opts.getAbsolutePath());
        } catch (Throwable t) {
            System.err.println("[EquantMC] Could not write options.txt: " + t);
        }
    }

    public static void main(String[] args) {
        System.setProperty("os.name", "Linux");
        System.setProperty("awt.toolkit", "EqToolkit");
        String user = (args.length >= 1) ? args[0] : "EquantPlayer";
        int w = (args.length >= 2) ? Integer.parseInt(args[1]) : 640;
        int h = (args.length >= 3) ? Integer.parseInt(args[2]) : 480;

        String home = System.getProperty("user.home", "/tmp");
        writeOptimizedOptions(new File(home, ".minecraft"));

        System.out.println("[EquantMC] Launching Minecraft 1.0.0 as '" + user + "' (" + w + "x" + h + ")");
        EqMinecraftLauncher mc = new EqMinecraftLauncher(w, h);
        mc.l = "www.minecraft.net";
        mc.k = new dr(user, "-");
        mc.run();
    }
}
