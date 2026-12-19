package flywheel.runtime;

/** A string. Its text holds one char per UTF-8 byte, so it carries arbitrary bytes. */
public final class Str extends Obj {
    private int characters = -1;

    Str(String text) {
        super(STRING, text);
    }
    int length() {
        int n = characters;
        if (n < 0)
            characters = n = Text.length(text);
        return n;
    }
    void append(String more) {
        text += more;
        characters = -1;
    }
}
