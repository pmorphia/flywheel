package flywheel.runtime;

import java.lang.invoke.MethodHandle;
import java.util.ArrayList;

/** An object with slots: an array, a tuple, an instance, a box, ... */
public class Node extends Obj {
    Vec slots;
    /** An instance's class: the identity `is` and virtual calls compare, and its field names. */
    ClassInfo type;
    boolean frozen;
    boolean finalized; // its destructors have run
    boolean leaf;      // an instance that can never be part of a reference cycle
    // Cycle collector state: membership in the possible-roots list and trial-deletion marks.
    boolean buffered;
    byte color;
    int count;
    Node previous, next;

    Node(int kind) {
        super(kind, "");
        slots = new Vec();
    }
    Node(int kind, Vec slots) {
        super(kind, "");
        this.slots = slots;
    }
    static Node make(int kind) {
        switch (kind) {
        case ELEMENT:
            return new Element("");
        case MAP:
        case SET:
            return new Table(kind);
        case JSON:
        case ERROR:
        case WEAK:
        case CLOSURE:
        case RESOURCE:
            return new Rare(kind);
        default:
            return new Node(kind);
        }
    }
    boolean mayFormCycles() {
        switch (kind) {
        case ARRAY:
        case INSTANCE:
        case ELEMENT:
        case MAP:
        case TUPLE:
        case RESULT:
        case CLOSURE:
        case BOX:
        case SET:
            return !leaf;
        default:
            return false;
        }
    }
    String typeName() {
        return type == null ? "" : type.name;
    }
    Object field(int i) {
        return slots.ref(i);
    }
    String fieldText(int i) {
        Object o = slots.ref(i);
        return o instanceof Obj ? ((Obj) o).text : "";
    }

    static final class ClassInfo {
        final String name;
        final String[] fields;
        final int[] kinds;
        ClassInfo(String name, String[] fields) {
            this.name = name;
            this.fields = fields;
            kinds = new int[Math.max(fields.length, 1)];
        }
    }
    /** A function-valued markup attribute such as onclick={function() ...}. */
    static final class Event {
        String name;
        int arity;
        Object handler;
    }
    static final class Element extends Node {
        /** Names and values in turn. */
        ArrayList<String> attributes = new ArrayList<>(0);
        ArrayList<Event> events;
        Element parent; // the latest parent
        Element(String tag) {
            super(ELEMENT);
            text = tag;
        }
        String attribute(String name) {
            for (int i = 0; i < attributes.size(); i += 2)
                if (attributes.get(i).equals(name))
                    return attributes.get(i + 1);
            return null;
        }
        void attribute(String name, String value) {
            for (int i = 0; i < attributes.size(); i += 2)
                if (attributes.get(i).equals(name)) {
                    attributes.set(i + 1, value);
                    return;
                }
            attributes.add(name);
            attributes.add(value);
        }
    }
    static final class Rare extends Node {
        String errorType = "";
        int[] trace;       // a caught error: where it was thrown
        Throwable cause;   // a Java exception behind an error
        Json json;
        MethodHandle code; // a closure's function; its captures are in slots
        WeakCell link;     // the cell a weak reference reads
        AutoCloseable resource; // a file, socket, thread, ...
        Rare(int kind) {
            super(kind);
        }
    }
}
