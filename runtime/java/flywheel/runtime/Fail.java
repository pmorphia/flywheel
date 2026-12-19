package flywheel.runtime;

/** A failure inside the runtime; the generated call wrapper turns it into the pending error. */
public final class Fail extends RuntimeException {
    private static final long serialVersionUID = 1;
    final String type, text; // byte strings, as everywhere in the runtime

    Fail(String text, String type) {
        super(Text.unicode(text), null, false, false);
        this.type = type;
        this.text = text;
    }
    Fail(String text) {
        this(text, "RuntimeError");
    }
}
