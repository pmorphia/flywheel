package net.fabricmc.api;

/** Stands in for Fabric Loader's interface, so jars can be tested without it. */
public interface ModInitializer {
    void onInitialize();
}
