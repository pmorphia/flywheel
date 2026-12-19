package flywheel.runtime;

/**
 * A reference-counted Flywheel value: a string (Str), or a container or other object (Node).
 * Counts decide when destructors run and weak references end; the JVM frees the memory.
 */
public abstract class Obj {
    static final int STRING = 0, ARRAY = 1, INSTANCE = 2, ELEMENT = 3, JSON = 4, MAP = 5, ERROR = 6,
        TUPLE = 7, RESULT = 8, WINDOW = 9, WEAK = 10, CLOSURE = 11, BOX = 12, SET = 13, RESOURCE = 14;
    int refs = 1;
    final byte kind;
    /** A byte string: a string's contents, an element's tag, an error's message, a class's name. */
    String text;
    WeakCell weak;

    Obj(int kind, String text) {
        this.kind = (byte) kind;
        this.text = text;
        Core.born();
    }
    /** Shared by an object and its weak references; cleared when the object is destroyed. */
    static final class WeakCell {
        Obj target;
    }
}
