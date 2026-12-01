import org.lwjgl.opengl.Display;
import org.lwjgl.opengl.DisplayMode;
import org.lwjgl.opengl.GL11;
import org.lwjgl.openal.AL;

public class LwjglTest {
    public static void main(String[] args) throws Exception {
        System.out.println("LwjglTest: creating Display 640x480...");
        Display.setDisplayMode(new DisplayMode(640, 480));
        Display.setTitle("LWJGL + OSMesa on EquantOS");
        Display.create();
        System.out.println("GL_VENDOR=" + GL11.glGetString(GL11.GL_VENDOR));
        System.out.println("GL_RENDERER=" + GL11.glGetString(GL11.GL_RENDERER));

        try {
            AL.create();
            System.out.println("OpenAL initialized!");
        } catch (Throwable t) {
            System.out.println("OpenAL init skipped: " + t);
        }

        GL11.glEnable(GL11.GL_DEPTH_TEST);
        GL11.glMatrixMode(GL11.GL_PROJECTION);
        GL11.glLoadIdentity();
        GL11.glFrustum(-0.08, 0.08, -0.06, 0.06, 0.1, 100.0);

        for (int f = 0; f < 180 && !Display.isCloseRequested(); f++) {
            GL11.glClearColor(0.12f, 0.18f, 0.28f, 1.0f);
            GL11.glClear(GL11.GL_COLOR_BUFFER_BIT | GL11.GL_DEPTH_BUFFER_BIT);
            GL11.glMatrixMode(GL11.GL_MODELVIEW);
            GL11.glLoadIdentity();
            GL11.glTranslatef(0.0f, 0.0f, -3.5f);
            GL11.glRotatef(f * 2.0f, 1.0f, 0.7f, 0.3f);

            GL11.glBegin(GL11.GL_QUADS);
            GL11.glColor3f(0.30f, 0.78f, 0.30f);
            GL11.glVertex3f(-1,-1, 1); GL11.glVertex3f( 1,-1, 1); GL11.glVertex3f( 1, 1, 1); GL11.glVertex3f(-1, 1, 1);
            GL11.glColor3f(0.55f, 0.36f, 0.22f);
            GL11.glVertex3f(-1,-1,-1); GL11.glVertex3f(-1, 1,-1); GL11.glVertex3f( 1, 1,-1); GL11.glVertex3f( 1,-1,-1);
            GL11.glColor3f(0.35f, 0.70f, 0.95f);
            GL11.glVertex3f(-1, 1,-1); GL11.glVertex3f(-1, 1, 1); GL11.glVertex3f( 1, 1, 1); GL11.glVertex3f( 1, 1,-1);
            GL11.glColor3f(0.45f, 0.45f, 0.48f);
            GL11.glVertex3f(-1,-1,-1); GL11.glVertex3f( 1,-1,-1); GL11.glVertex3f( 1,-1, 1); GL11.glVertex3f(-1,-1, 1);
            GL11.glColor3f(0.95f, 0.75f, 0.20f);
            GL11.glVertex3f( 1,-1,-1); GL11.glVertex3f( 1, 1,-1); GL11.glVertex3f( 1, 1, 1); GL11.glVertex3f( 1,-1, 1);
            GL11.glColor3f(0.85f, 0.22f, 0.22f);
            GL11.glVertex3f(-1,-1,-1); GL11.glVertex3f(-1,-1, 1); GL11.glVertex3f(-1, 1, 1); GL11.glVertex3f(-1, 1,-1);
            GL11.glEnd();

            Display.update();
            Display.sync(60);
        }

        if (AL.isCreated()) AL.destroy();
        Display.destroy();
        System.out.println("LwjglTest: done!");
    }
}
