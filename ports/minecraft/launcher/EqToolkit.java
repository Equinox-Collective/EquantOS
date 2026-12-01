import gnu.java.awt.ClasspathToolkit;
import gnu.java.awt.EmbeddedWindow;
import gnu.java.awt.peer.ClasspathFontPeer;
import gnu.java.awt.peer.EmbeddedWindowPeer;
import java.awt.*;
import java.awt.datatransfer.Clipboard;
import java.awt.dnd.DragGestureEvent;
import java.awt.dnd.peer.DragSourceContextPeer;
import java.awt.font.TextAttribute;
import java.awt.im.InputMethodHighlight;
import java.awt.image.BufferedImage;
import java.awt.image.ColorModel;
import java.awt.image.ImageObserver;
import java.awt.image.ImageProducer;
import java.awt.peer.*;
import java.io.InputStream;
import java.net.URL;
import java.util.Collections;
import java.util.Locale;
import java.util.Map;
import java.util.Properties;

public class EqToolkit extends ClasspathToolkit {
    private final EventQueue queue = new EventQueue();
    private final GraphicsEnvironment ge = new EqGraphicsEnvironment();

    public static class EqGraphicsEnvironment extends GraphicsEnvironment {
        public GraphicsDevice[] getScreenDevices() { return new GraphicsDevice[0]; }
        public GraphicsDevice getDefaultScreenDevice() { return null; }
        public Graphics2D createGraphics(BufferedImage img) { return new EqGraphics2D(img); }
        public Font[] getAllFonts() { return new Font[0]; }
        public String[] getAvailableFontFamilyNames() { return new String[] { "Dialog" }; }
        public String[] getAvailableFontFamilyNames(Locale l) { return getAvailableFontFamilyNames(); }
    }

    public GraphicsEnvironment getLocalGraphicsEnvironment() { return ge; }
    public ClasspathFontPeer getClasspathFontPeer(String name, Map attrs) { return null; }
    public Font createFont(int format, InputStream stream) { return null; }
    public RobotPeer createRobot(GraphicsDevice screen) { return null; }
    public EmbeddedWindowPeer createEmbeddedWindow(EmbeddedWindow w) { return null; }

    protected DesktopPeer createDesktopPeer(Desktop t) { return null; }
    protected ButtonPeer createButton(Button t) { return null; }
    protected TextFieldPeer createTextField(TextField t) { return null; }
    protected LabelPeer createLabel(Label t) { return null; }
    protected ListPeer createList(List t) { return null; }
    protected CheckboxPeer createCheckbox(Checkbox t) { return null; }
    protected ScrollbarPeer createScrollbar(Scrollbar t) { return null; }
    protected ScrollPanePeer createScrollPane(ScrollPane t) { return null; }
    protected TextAreaPeer createTextArea(TextArea t) { return null; }
    protected ChoicePeer createChoice(Choice t) { return null; }
    protected FramePeer createFrame(Frame t) { return null; }
    protected CanvasPeer createCanvas(Canvas t) { return null; }
    protected PanelPeer createPanel(Panel t) { return null; }
    protected WindowPeer createWindow(Window t) { return null; }
    protected DialogPeer createDialog(Dialog t) { return null; }
    protected MenuBarPeer createMenuBar(MenuBar t) { return null; }
    protected MenuPeer createMenu(Menu t) { return null; }
    protected PopupMenuPeer createPopupMenu(PopupMenu t) { return null; }
    protected MenuItemPeer createMenuItem(MenuItem t) { return null; }
    protected FileDialogPeer createFileDialog(FileDialog t) { return null; }
    protected CheckboxMenuItemPeer createCheckboxMenuItem(CheckboxMenuItem t) { return null; }
    protected FontPeer getFontPeer(String name, int style) { return null; }
    public DragSourceContextPeer createDragSourceContextPeer(DragGestureEvent e) { return null; }

    public Dimension getScreenSize() { return new Dimension(1600, 900); }
    public int getScreenResolution() { return 96; }
    public ColorModel getColorModel() { return ColorModel.getRGBdefault(); }
    public String[] getFontList() { return new String[] { "Dialog" }; }
    public FontMetrics getFontMetrics(Font f) { return null; }
    public void sync() {}
    public Image getImage(String filename) { return null; }
    public Image getImage(URL url) { return null; }
    public Image createImage(String filename) { return null; }
    public Image createImage(URL url) { return null; }
    public boolean prepareImage(Image img, int w, int h, ImageObserver o) { return true; }
    public int checkImage(Image img, int w, int h, ImageObserver o) { return ImageObserver.ALLBITS; }
    public Image createImage(ImageProducer producer) { return null; }
    public Image createImage(byte[] data, int offset, int len) { return null; }
    public PrintJob getPrintJob(Frame f, String title, Properties p) { return null; }
    public void beep() {}
    public Clipboard getSystemClipboard() { return new Clipboard("System"); }
    protected EventQueue getSystemEventQueueImpl() { return queue; }
    public boolean isModalityTypeSupported(Dialog.ModalityType m) { return false; }
    public boolean isModalExclusionTypeSupported(Dialog.ModalExclusionType m) { return false; }
    public Map<TextAttribute, ?> mapInputMethodHighlight(InputMethodHighlight h) {
        return Collections.emptyMap();
    }
}
