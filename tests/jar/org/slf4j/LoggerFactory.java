package org.slf4j;

/** Stands in for slf4j: log lines go to standard output. */
public final class LoggerFactory {
    public static Logger getLogger(String name) {
        return message -> System.out.println("[" + name + "] " + message);
    }
}
