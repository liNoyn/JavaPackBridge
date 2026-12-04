// Builds Kiln's block state table (Bedrock state -> Java state) with Chunker's block mappings.
// Chunker: https://github.com/HiveGamesOSS/Chunker (MIT, Copyright (c) 2024 Hive Games).
//
// Build Chunker (gradlew :cli:shadowJar), then:
//   javac -cp chunker-cli.jar -d out GenerateStateMap.java
//   java -cp chunker-cli.jar;out GenerateStateMap <Chunker>/cli/data/bedrock/1.26.60.0/block_states.json 1.26.60 26.4 ../../data/state_map.json
//
// Java 26.4 is the newest target Chunker knows; it uses the same block names as 1.21.11 for every block both have,
// and also maps the newer blocks.
//
// Every Bedrock block state the game knows is read through Chunker's Bedrock reader and written through its Java
// writer. Keys and values look like "minecraft:lever[lever_direction=north,open_bit=0]" (states sorted by name,
// Bedrock bytes as 0/1), the same format the converter has always read.

import com.google.gson.Gson;
import com.google.gson.GsonBuilder;
import com.google.gson.JsonArray;
import com.google.gson.JsonElement;
import com.google.gson.JsonObject;
import com.google.gson.JsonParser;
import com.hivemc.chunker.conversion.WorldConverter;
import com.hivemc.chunker.conversion.encoding.base.Version;
import com.hivemc.chunker.conversion.encoding.bedrock.base.resolver.identifier.BedrockBlockIdentifierResolver;
import com.hivemc.chunker.conversion.encoding.java.base.resolver.identifier.JavaBlockIdentifierResolver;
import com.hivemc.chunker.conversion.intermediate.column.chunk.identifier.ChunkerBlockIdentifier;
import com.hivemc.chunker.mapping.identifier.Identifier;
import com.hivemc.chunker.mapping.identifier.states.StateValue;
import com.hivemc.chunker.mapping.identifier.states.StateValueBoolean;
import com.hivemc.chunker.mapping.identifier.states.StateValueInt;
import com.hivemc.chunker.mapping.identifier.states.StateValueString;

import java.io.Reader;
import java.io.Writer;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.HashMap;
import java.util.Map;
import java.util.Optional;
import java.util.TreeMap;
import java.util.UUID;

public class GenerateStateMap {
    public static void main(String[] args) throws Exception {
        if (args.length != 4) {
            System.err.println("Usage: GenerateStateMap <bedrock block_states.json> <bedrock version> <java version> <output.json>");
            System.exit(2);
        }
        Version bedrockVersion = Version.fromString(args[1]);
        Version javaVersion    = Version.fromString(args[2]);
        WorldConverter converter = new WorldConverter(UUID.randomUUID());
        BedrockBlockIdentifierResolver bedrock = new BedrockBlockIdentifierResolver(converter, bedrockVersion, true, false);
        JavaBlockIdentifierResolver    java    = new JavaBlockIdentifierResolver(converter, javaVersion, false, false);

        JsonArray blocks;
        try (Reader in = Files.newBufferedReader(Path.of(args[0]), StandardCharsets.UTF_8)) {
            blocks = JsonParser.parseReader(in).getAsJsonObject().getAsJsonArray("blocks");
        }
        TreeMap<String, String> out = new TreeMap<>();
        int unmapped = 0;
        for (JsonElement element : blocks) {
            JsonObject block = element.getAsJsonObject();
            String name = block.get("name").getAsString();
            Map<String, StateValue<?>> states = new HashMap<>();
            TreeMap<String, String> key = new TreeMap<>();
            for (JsonElement s : block.getAsJsonArray("states")) {
                JsonObject state = s.getAsJsonObject();
                String stateName = state.get("name").getAsString();
                String type = state.get("type").getAsString();
                JsonElement value = state.get("value");
                switch (type) {
                    case "byte" -> {
                        boolean on = value.getAsInt() != 0;
                        states.put(stateName, on ? StateValueBoolean.TRUE : StateValueBoolean.FALSE);
                        key.put(stateName, on ? "1" : "0");
                    }
                    case "int" -> {
                        states.put(stateName, new StateValueInt(value.getAsInt()));
                        key.put(stateName, Integer.toString(value.getAsInt()));
                    }
                    default -> {
                        states.put(stateName, new StateValueString(value.getAsString()));
                        key.put(stateName, value.getAsString());
                    }
                }
            }
            states.put("waterlogged", StateValueBoolean.FALSE);
            Optional<Identifier> javaState = bedrock.to(new Identifier(name, states)).flatMap(java::from);
            // Education Edition hardened glass looks like plain glass: map it as the plain block.
            if (javaState.isEmpty() && name.startsWith("minecraft:hard_"))
                javaState = bedrock.to(new Identifier("minecraft:" + name.substring("minecraft:hard_".length()), states)).flatMap(java::from);
            if (javaState.isEmpty() || !javaState.get().isVanilla()) {
                ++unmapped;
                continue;
            }
            out.put(name + format(key), javaState.get().getIdentifier() + format(javaStates(javaState.get())));
        }
        try (Writer w = Files.newBufferedWriter(Path.of(args[3]), StandardCharsets.UTF_8)) {
            // One entry per line keeps diffs between regenerated tables readable.
            Gson gson = new GsonBuilder().disableHtmlEscaping().create();
            w.write("{\n");
            int n = 0;
            for (var e : out.entrySet()) {
                w.write(gson.toJson(e.getKey()) + ":" + gson.toJson(e.getValue()) + (++n < out.size() ? ",\n" : "\n"));
            }
            w.write("}\n");
        }
        System.out.println("Bedrock states: " + blocks.size() + ", mapped: " + out.size() + ", unmapped: " + unmapped);
    }

    static TreeMap<String, String> javaStates(Identifier id) {
        TreeMap<String, String> m = new TreeMap<>();
        for (var e : id.getStates().entrySet()) {
            StateValue<?> v = e.getValue();
            String text;
            if (v instanceof StateValueBoolean b) text = Boolean.toString(b.getValue());
            else if (v instanceof StateValueInt i) text = Integer.toString(i.getValue());
            else text = String.valueOf(((StateValueString) v).getValue());
            m.put(e.getKey(), text);
        }
        return m;
    }

    static String format(TreeMap<String, String> states) {
        if (states.isEmpty()) return "";
        StringBuilder b = new StringBuilder("[");
        for (var e : states.entrySet()) {
            if (b.length() > 1) b.append(',');
            b.append(e.getKey()).append('=').append(e.getValue());
        }
        return b.append(']').toString();
    }
}
