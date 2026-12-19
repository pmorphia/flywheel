package flywheel.runtime;

/** An uncaught Flywheel error, as Java code that called into the program sees it. */
public final class FlywheelError extends RuntimeException {
    private static final long serialVersionUID = 1;
    /** The error's type as written in the source, such as ValueError. */
    public final String type;
    /** Its message alone; getMessage() starts with the type. */
    public final String text;

    FlywheelError(String type, String message, StackTraceElement[] trace, Throwable cause) {
        super(message.isEmpty() ? type : type + ": " + message, cause);
        this.type = type;
        this.text = message;
        if (trace.length > 0)
            setStackTrace(trace);
    }
}
