import java.awt.*;
import java.awt.font.FontRenderContext;
import java.awt.font.GlyphVector;
import java.awt.geom.AffineTransform;
import java.awt.image.BufferedImage;
import java.awt.image.BufferedImageOp;
import java.awt.image.ImageObserver;
import java.awt.image.RenderedImage;
import java.awt.image.renderable.RenderableImage;
import java.text.AttributedCharacterIterator;
import java.util.Map;

public class EqGraphics2D extends Graphics2D {
    private final BufferedImage target;
    private Color color = Color.WHITE;
    private Color bg = Color.BLACK;
    private Font font = new Font("Dialog", Font.PLAIN, 12);
    private AffineTransform tx = new AffineTransform();
    private Shape clip;

    public EqGraphics2D(BufferedImage target) {
        this.target = target;
    }

    public Graphics create() { return new EqGraphics2D(target); }
    public Color getColor() { return color; }
    public void setColor(Color c) { if (c != null) color = c; }
    public void setPaintMode() {}
    public void setXORMode(Color c) {}
    public Font getFont() { return font; }
    public void setFont(Font f) { if (f != null) font = f; }
    public FontMetrics getFontMetrics(Font f) { return null; }
    public Rectangle getClipBounds() {
        return target != null ? new Rectangle(0, 0, target.getWidth(), target.getHeight()) : new Rectangle();
    }
    public void clipRect(int x, int y, int w, int h) {}
    public void setClip(int x, int y, int w, int h) { clip = new Rectangle(x, y, w, h); }
    public Shape getClip() { return clip; }
    public void setClip(Shape s) { clip = s; }
    public void copyArea(int x, int y, int w, int h, int dx, int dy) {}
    public void drawLine(int x1, int y1, int x2, int y2) {}
    public void fillRect(int x, int y, int w, int h) {
        if (target == null) return;
        int argb = color.getRGB();
        int x0 = Math.max(0, x), y0 = Math.max(0, y);
        int x1 = Math.min(target.getWidth(), x + w);
        int y1 = Math.min(target.getHeight(), y + h);
        for (int py = y0; py < y1; py++)
            for (int px = x0; px < x1; px++)
                target.setRGB(px, py, argb);
    }
    public void clearRect(int x, int y, int w, int h) {
        Color old = color; color = bg; fillRect(x, y, w, h); color = old;
    }
    public void drawRoundRect(int x, int y, int w, int h, int aw, int ah) {}
    public void fillRoundRect(int x, int y, int w, int h, int aw, int ah) { fillRect(x, y, w, h); }
    public void drawOval(int x, int y, int w, int h) {}
    public void fillOval(int x, int y, int w, int h) {}
    public void drawArc(int x, int y, int w, int h, int sa, int aa) {}
    public void fillArc(int x, int y, int w, int h, int sa, int aa) {}
    public void drawPolyline(int[] xp, int[] yp, int n) {}
    public void drawPolygon(int[] xp, int[] yp, int n) {}
    public void fillPolygon(int[] xp, int[] yp, int n) {}
    public void drawString(String s, int x, int y) {}
    public void drawString(String s, float x, float y) {}
    public void drawString(AttributedCharacterIterator it, int x, int y) {}
    public void drawString(AttributedCharacterIterator it, float x, float y) {}
    public void drawGlyphVector(GlyphVector g, float x, float y) {}
    public void draw(Shape s) {}
    public void fill(Shape s) {}
    public boolean hit(Rectangle r, Shape s, boolean onStroke) { return false; }
    public GraphicsConfiguration getDeviceConfiguration() { return null; }
    public void setComposite(Composite comp) {}
    public void setPaint(Paint paint) { if (paint instanceof Color) color = (Color) paint; }
    public void setStroke(Stroke s) {}
    public void setRenderingHint(RenderingHints.Key k, Object v) {}
    public Object getRenderingHint(RenderingHints.Key k) { return null; }
    public void setRenderingHints(Map<?, ?> hints) {}
    public void addRenderingHints(Map<?, ?> hints) {}
    public RenderingHints getRenderingHints() { return new RenderingHints(null); }
    public void translate(int x, int y) { tx.translate(x, y); }
    public void translate(double x, double y) { tx.translate(x, y); }
    public void rotate(double theta) { tx.rotate(theta); }
    public void rotate(double theta, double x, double y) { tx.rotate(theta, x, y); }
    public void scale(double sx, double sy) { tx.scale(sx, sy); }
    public void shear(double shx, double shy) { tx.shear(shx, shy); }
    public void transform(AffineTransform t) { tx.concatenate(t); }
    public void setTransform(AffineTransform t) { tx = new AffineTransform(t); }
    public AffineTransform getTransform() { return new AffineTransform(tx); }
    public Paint getPaint() { return color; }
    public Composite getComposite() { return AlphaComposite.SrcOver; }
    public void setBackground(Color c) { if (c != null) bg = c; }
    public Color getBackground() { return bg; }
    public Stroke getStroke() { return new BasicStroke(); }
    public void clip(Shape s) {}
    public FontRenderContext getFontRenderContext() { return new FontRenderContext(null, false, false); }
    public boolean drawImage(Image img, AffineTransform xform, ImageObserver obs) { return true; }
    public void drawImage(BufferedImage img, BufferedImageOp op, int x, int y) {}
    public void drawRenderedImage(RenderedImage img, AffineTransform xform) {}
    public void drawRenderableImage(RenderableImage img, AffineTransform xform) {}
    public boolean drawImage(Image img, int x, int y, ImageObserver o) {
        if (target == null || !(img instanceof BufferedImage)) return true;
        BufferedImage src = (BufferedImage) img;
        return drawImage(img, x, y, x + src.getWidth(), y + src.getHeight(), 0, 0, src.getWidth(), src.getHeight(), o);
    }
    public boolean drawImage(Image img, int x, int y, int w, int h, ImageObserver o) {
        if (target == null || !(img instanceof BufferedImage)) return true;
        BufferedImage src = (BufferedImage) img;
        return drawImage(img, x, y, x + w, y + h, 0, 0, src.getWidth(), src.getHeight(), o);
    }
    public boolean drawImage(Image img, int x, int y, Color bgc, ImageObserver o) { return drawImage(img, x, y, o); }
    public boolean drawImage(Image img, int x, int y, int w, int h, Color bgc, ImageObserver o) { return drawImage(img, x, y, w, h, o); }
    public boolean drawImage(Image img, int dx1, int dy1, int dx2, int dy2, int sx1, int sy1, int sx2, int sy2, ImageObserver o) {
        if (target == null || !(img instanceof BufferedImage)) return true;
        BufferedImage src = (BufferedImage) img;
        int dw = dx2 - dx1, dh = dy2 - dy1;
        int sw = sx2 - sx1, sh = sy2 - sy1;
        if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return true;
        for (int dy = 0; dy < dh; dy++) {
            int py = dy1 + dy;
            if (py < 0 || py >= target.getHeight()) continue;
            int sy = sy1 + (dy * sh) / dh;
            if (sy < 0 || sy >= src.getHeight()) continue;
            for (int dx = 0; dx < dw; dx++) {
                int px = dx1 + dx;
                if (px < 0 || px >= target.getWidth()) continue;
                int sx = sx1 + (dx * sw) / dw;
                if (sx >= 0 && sx < src.getWidth()) target.setRGB(px, py, src.getRGB(sx, sy));
            }
        }
        return true;
    }
    public boolean drawImage(Image img, int dx1, int dy1, int dx2, int dy2, int sx1, int sy1, int sx2, int sy2, Color bgc, ImageObserver o) {
        return drawImage(img, dx1, dy1, dx2, dy2, sx1, sy1, sx2, sy2, o);
    }
    public void dispose() {}
}
