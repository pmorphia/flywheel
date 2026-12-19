import java.io.File;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.charset.StandardCharsets;
import java.util.regex.Pattern;
import net.fabricmc.api.ModInitializer;

/** Loads a jar as Fabric Loader would: reads its entry point and calls onInitialize(). */
public final class Harness {
    public static void main(String[] args) throws Exception {
        System.setOut(new java.io.PrintStream(System.out, true, StandardCharsets.UTF_8));
        for (String jar : args) {
            try (var loader = new URLClassLoader(new URL[] {new File(jar).toURI().toURL()})) {
                var info = new String(
                        loader.getResourceAsStream("fabric.mod.json").readAllBytes(), StandardCharsets.UTF_8);
                var entry = Pattern.compile("\"main\"\\s*:\\s*\\[\\s*\"([^\"]+)\"").matcher(info);
                if (!entry.find())
                    throw new IllegalStateException("no main entry point in " + info);
                var type = Class.forName(entry.group(1), true, loader);
                try {
                    ((ModInitializer) type.getConstructor().newInstance()).onInitialize();
                } catch (RuntimeException e) {
                    System.out.println(e);
                }
            }
        }
    }
}
