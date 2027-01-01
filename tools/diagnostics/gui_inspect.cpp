module;
#include <arpa/inet.h>
#include <cerrno>
#include <sys/socket.h>
#include <unistd.h>
#include <openssl/evp.h>
/// Inspect the packaged Iced application through its opt-in loopback endpoint.
export module mmltk.tools.gui_inspect;
import std;
import mmltk.tools.cpp_support;

namespace {
/// Reuse the tool runner's error handling, descriptors and JSON I/O.
using namespace mmltk::tools;
/// Reject oversized length prefixes before allocating the response buffer.
constexpr std::size_t maximum_packet = 64U << 20;

/// Report a failed command or wire precondition to the inspector entry point.
void require(bool valid, std::string message) {
  if (!valid)
    throw ToolError(std::move(message));
}

/// One synchronous inspector connection. Actions held on it span calls until released.
class Browser {
  /// Connected loopback stream owned through the final release request.
  FileDescriptor socket_;
  /// Correlate each response with the last command sent on this connection.
  unsigned sequence_{};

  /// Read exactly size bytes into caller storage or fail on timeout or disconnect.
  void read(void* destination, std::size_t size) {
    auto* bytes = static_cast<char*>(destination);
    while (size) {
      const auto count = ::recv(socket_.get(), bytes, size, 0);
      if (count < 0 && errno == EINTR)
        continue;
      require(count > 0, "GUI inspector socket closed or timed out");
      bytes += count;
      size -= static_cast<std::size_t>(count);
    }
  }

  /// Parse one decimal-length-prefixed JSON message from the stream.
  json receive() {
    std::size_t size{};
    for (unsigned digits = 0;; ++digits) {
      char c{};
      read(&c, 1);
      if (c == ':' && digits)
        break;
      require(digits < 9 && c >= '0' && c <= '9', "Invalid GUI inspector packet length");
      size = size * 10 + static_cast<unsigned>(c - '0');
      require(size <= maximum_packet, "GUI inspector response exceeds 64 MiB");
    }
    std::string payload(size, '\0');
    read(payload.data(), size);
    return json::parse(payload);
  }

public:
  /// Connect on IPv4 loopback and verify the host's protocol greeting before sending input.
  explicit Browser(unsigned port) : socket_(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
    require(socket_.get() >= 0, "Cannot create GUI inspector socket");
    const timeval timeout{15, 0};
    require(
        ::setsockopt(socket_.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
            ::setsockopt(socket_.get(), SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0,
        "Cannot configure GUI inspector timeout");
    const sockaddr_in address{.sin_family = AF_INET,
                              .sin_port = htons(static_cast<std::uint16_t>(port)),
                              .sin_addr = {.s_addr = htonl(INADDR_LOOPBACK)},
                              .sin_zero = {}};
    require(
        ::connect(socket_.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0,
        "GUI inspector is unavailable on localhost:" + std::to_string(port) +
            "; launch with MMLTK_GUI_INSPECT_PORT=" + std::to_string(port) + " ./mmltk --gui");
    const auto greeting = receive();
    require(greeting.value("mmltkInspectorProtocol", 0) == 1, "Unsupported GUI inspector protocol");
  }

  /// Attempt to release held input without masking an earlier inspection failure.
  ~Browser() {
    try {
      call("release");
    } catch (...) {
    }
  }

  /// Return the matching result or reject an out-of-sequence reply or host error.
  json call(std::string_view command, json parameters = json::object()) {
    const auto id = ++sequence_;
    const auto payload = json::array({0, id, command, std::move(parameters)}).dump();
    const auto packet = std::to_string(payload.size()) + ':' + payload;
    std::size_t sent{};
    while (sent < packet.size()) {
      const auto count =
          ::send(socket_.get(), packet.data() + sent, packet.size() - sent, MSG_NOSIGNAL);
      if (count < 0 && errno == EINTR)
        continue;
      require(count > 0, "Cannot send GUI inspector command");
      sent += static_cast<std::size_t>(count);
    }
    auto response = receive();
    require(response.is_array() && response.size() == 4 && response[0] == 1 && response[1] == id,
            "Unexpected GUI inspector response identity");
    require(response[2].is_null(), "GUI inspector: " + response[2].dump());
    return std::move(response[3]);
  }

  /// Run a function body in the application page. Async calls receive a completion callback.
  json script(const std::string& body, json arguments = json::array(), bool async = false) {
    return call("script", {{"script", body}, {"args", std::move(arguments)}, {"async", async}});
  }

  /// Await an Iced operation tree. Request presentation to include products and canvas state.
  json layout(bool presentation = false) {
    auto result = script(R"JS(
const done = arguments[arguments.length - 1];
if (!window.mmltkInspector) { done({error:'Iced inspector is not enabled on this page'}); return; }
const presentation = arguments[0];
window.mmltkInspector.layout({products:presentation}).then(layout => {
  if (presentation) {
    const canvas = document.querySelector('canvas');
    const configuration = canvas.getContext('webgpu').getConfiguration();
    layout.presentation = {
      backing: [canvas.width, canvas.height], cursor: window.getComputedStyle(canvas).cursor,
      focus: document.activeElement?.localName ?? null, active: document.hasFocus(),
      screen: [screen.availWidth, screen.availHeight], preferredFormat: navigator.gpu.getPreferredCanvasFormat(),
      format: configuration.format, alphaMode: configuration.alphaMode,
    };
  }
  done(layout);
}).catch(error => done({error:String(error)}));
)JS",
                         json::array({presentation}), true);
    require(result.is_object() && !result.contains("error"),
            "Cannot inspect Iced layout: " + result.dump());
    return result;
  }

  /// Submit one pointer, wheel or keyboard source as an action sequence.
  void actions(json source) { call("actions", {{"actions", json::array({std::move(source)})}}); }
};

/// Command-line names and values before command-specific parsing.
using Options = std::map<std::string, std::string>;

/// Parse a complete decimal integer. Use the fallback only when the option is absent.
int number(const Options& options, const std::string& name, int fallback = 0) {
  const auto found = options.find(name);
  if (found == options.end())
    return fallback;
  int value{};
  const auto& text = found->second;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
  require(result.ec == std::errc{} && result.ptr == text.data() + text.size(),
          "Expected an integer for " + name);
  return value;
}

/// Resolve CSS coordinates or the center of a visible control clipped to the viewport.
/// Offscreen controls require the caller to scroll the owning pane and request layout again.
std::pair<int, int> point(const Options& options, const json& layout) {
  if (const auto id = options.find("--id"); id != options.end()) {
    for (const auto& node : layout.at("nodes")) {
      if (node["id"] != id->second || node["visible"].is_null())
        continue;
      const auto& r = node["visible"];
      const auto& viewport = layout.at("viewport");
      const double left = std::max(0., r[0].get<double>()), top = std::max(0., r[1].get<double>());
      const double right =
          std::min(viewport[0].get<double>(), r[0].get<double>() + r[2].get<double>());
      const double bottom =
          std::min(viewport[1].get<double>(), r[1].get<double>() + r[3].get<double>());
      require(right > left && bottom > top,
              "Control is offscreen; scroll its parent first: " + id->second);
      return {static_cast<int>((left + right) / 2), static_cast<int>((top + bottom) / 2)};
    }
    throw ToolError("Visible Iced control not found: " + id->second);
  }
  require(options.contains("--x") && options.contains("--y"),
          "Input requires --id CONTROL or --x X --y Y (CSS pixels)");
  return {number(options, "--x"), number(options, "--y")};
}

/// Position the pointer in viewport coordinates without interpolation.
json pointer_move(std::pair<int, int> p) {
  return {{"type", "pointerMove"},
          {"duration", 0},
          {"origin", "viewport"},
          {"x", p.first},
          {"y", p.second}};
}

/// Move to the target and press and release the primary mouse button.
void click(Browser& browser, std::pair<int, int> p) {
  browser.actions({{"type", "pointer"},
                   {"id", "inspector-pointer"},
                   {"parameters", {{"pointerType", "mouse"}}},
                   {"actions", json::array({pointer_move(p),
                                            {{"type", "pointerDown"}, {"button", 0}},
                                            {{"type", "pointerUp"}, {"button", 0}}})}});
}

/// Read unique visible fields in order using the clipboard. Each click must focus the intended
/// input and each copy must produce a fresh write, even for identical adjacent values.
/// Return text keyed by ID and leave focus, selection and clipboard contents changed.
json copy_fields(Browser& browser, const json& ids) {
  require(ids.is_array() && !ids.empty(), "copy-fields requires a JSON array of input ids");
  auto layout = browser.layout();
  auto result = json::object();
  const auto key = [](const char* type, const char* value) {
    return json{{"type", type}, {"value", value}};
  };
  for (const auto& name : ids) {
    const auto id = name.get<std::string>();
    require(!id.empty() && !result.contains(id), "Each field requires a unique id");
    click(browser, point({{"--id", id}}, layout));
    layout = browser.layout();
    // Iced's text_input and focusable operations report separate nodes.
    const auto& nodes = layout.at("nodes");
    require(!layout.value("truncated", false) &&
                std::ranges::any_of(nodes,
                                    [&](const auto& node) {
                                      return node.at("id") == id && node.at("kind") == "text_input";
                                    }),
            "Missing text input: " + id);
    require(std::ranges::any_of(nodes,
                                [&](const auto& node) {
                                  return node.at("id") == id && node.at("kind") == "focusable" &&
                                         node.at("focused") == true;
                                }),
            "Input did not receive focus: " + id);
    // Even identical adjacent values must have a new clipboard write.
    const auto sentinel = browser.script(
        "const token='mmltk-not-copied-'+performance.now(); return "
        "navigator.clipboard.writeText(token).then(()=>token);");
    require(sentinel.is_string(), "Could not initialize clipboard for " + id);
    browser.actions({{"type", "key"},
                     {"id", "inspector-keyboard"},
                     {"actions", json::array({key("keyDown", "\uE009"), key("keyDown", "a"),
                                              key("keyUp", "a"), key("keyDown", "c"),
                                              key("keyUp", "c"), key("keyUp", "\uE009")})}});
    auto copied = browser.script(R"JS(
   const token = arguments[0];
   return (async () => {
    const end = performance.now() + 1000;
    do {
     const text = await navigator.clipboard.readText();
     if (text !== token) return text;
     await new Promise(requestAnimationFrame);
    } while (performance.now() < end);
    return null;
   })();
  )JS",
                                 json::array({sentinel}));
    require(copied.is_string(), "No clipboard update after copying " + id);
    result[id] = std::move(copied);
  }
  return result;
}

/// Decode a bounded Base64 screenshot and verify the PNG signature before writing it.
std::string decode_png(const std::string& encoded) {
  require(!encoded.empty() && encoded.size() % 4 == 0 && encoded.size() <= maximum_packet,
          "Invalid screenshot encoding");
  std::string bytes(encoded.size() / 4 * 3, '\0');
  const int count = EVP_DecodeBlock(reinterpret_cast<unsigned char*>(bytes.data()),
                                    reinterpret_cast<const unsigned char*>(encoded.data()),
                                    static_cast<int>(encoded.size()));
  require(count >= 0, "Invalid screenshot base64");
  const auto padding = encoded.ends_with("==") ? 2U : encoded.ends_with('=') ? 1U : 0U;
  bytes.resize(static_cast<std::size_t>(count) - padding);
  require(bytes.starts_with(std::string_view{"\x89PNG\r\n\x1a\n", 8}),
          "Browser screenshot is not PNG");
  return bytes;
}

/// Pair the layout with its relative image path for local search and bounds highlighting.
std::string html_report(const json& layout, std::string image) {
  // JSON data lives in an inert script element; escape '<' to keep arbitrary
  // user-facing text from closing it. Image paths are inserted through JSON.
  auto payload = json{{"layout", layout}, {"image", std::move(image)}}.dump();
  std::string safe;
  for (const auto c : payload)
    safe += c == '<' ? "\\u003c" : std::string(1, c);
  return R"HTML(<!doctype html><meta charset="utf-8"><title>Iced layout inspection</title>
<style>body{margin:0;background:#181a1e;color:#e8e9ec;font:14px system-ui}header{padding:16px;border-bottom:1px solid #454950}main{display:grid;grid-template-columns:minmax(0,1fr) 340px;gap:16px;padding:16px}figure{margin:0;position:relative;align-self:start}img{display:block;width:100%}#mark{position:absolute;pointer-events:none;border:2px solid #ffae42;box-sizing:border-box}aside{max-height:85vh;overflow:auto}input{box-sizing:border-box;width:100%;padding:8px;background:#24272d;color:inherit;border:1px solid #69717d}button{display:block;text-align:left;width:100%;border:0;border-bottom:1px solid #454950;background:transparent;color:inherit;padding:8px;cursor:pointer}button:hover,button:focus-visible{background:#343a44}pre{white-space:pre-wrap;overflow-wrap:anywhere} @media(max-width:800px){main{grid-template-columns:1fr}}</style>
<header><strong>Iced layout inspection</strong><div id="status"></div><small>Operation tree: IDs, text and measured bounds. Canvas internals and styling remain in the owning component. Select a row to inspect placement against the PNG.</small></header>
<main><figure><img id="image" alt="Captured application"><div id="mark" hidden></div></figure><aside><input id="filter" aria-label="Filter controls" placeholder="Control ID or text"><div id="nodes"></div><pre id="detail"></pre></aside></main>
<script id="data" type="application/json">)HTML" +
         safe + R"HTML(</script><script>
const data=JSON.parse(document.querySelector('#data').textContent), layout=data.layout;
document.querySelector('#image').src=data.image;
document.querySelector('#status').textContent=`${layout.nodes.length} observations · ${layout.captureStable?'layout stable during screenshot':'layout changed during screenshot; capture again'}${layout.truncated?' · truncated':''}`;
const render=()=>{const list=document.querySelector('#nodes');list.replaceChildren();const query=document.querySelector('#filter').value.toLowerCase();layout.nodes.forEach((node,index)=>{if(!node.id&&!node.text)return;if(!`${node.id} ${node.text}`.toLowerCase().includes(query))return;const b=document.createElement('button');b.textContent=`${node.id||node.kind}: ${node.text||''}`;b.onclick=()=>{document.querySelector('#detail').textContent=JSON.stringify({index,...node},null,2);const mark=document.querySelector('#mark'),r=node.css;mark.hidden=false;mark.style.cssText=`left:${100*r[0]/layout.viewport[0]}%;top:${100*r[1]/layout.viewport[1]}%;width:${100*r[2]/layout.viewport[0]}%;height:${100*r[3]/layout.viewport[1]}%`;};list.appendChild(b);});};document.querySelector('#filter').oninput=render;render();
</script>)HTML";
}

/// Execute one command. Snapshot stability compares viewport, nodes and revision by default,
/// or the complete layouts on either side of a device-pixel capture.
int run(int argc, char** argv) {
  if (argc < 2 || std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h") {
    std::cout
        << "Usage: ./mmltk --gui-inspect COMMAND [--port 2828] [OPTIONS]\n"
           "Enable at launch: MMLTK_GUI_INSPECT_PORT=2828 ./mmltk --gui\n"
           "Optional at inspector launch for a separate test workspace\n"
           "  MMLTK_STUDIO_ELAPSED_MS=0..60000  Sample animations in milliseconds and record "
           "effects\n"
           "  MMLTK_STUDIO_FIXTURE=live|preparing|busy|interrupted  Model observations with a "
           "sample time\n"
           "  resize --width W --height H          Resize the native window; print measured "
           "content size\n"
           "  layout                              Iced operation tree as JSON\n"
           "  snapshot [--out PREFIX] [--device-pixels] [--actions FILE]\n"
           "                                      PNG, layout JSON and interactive HTML report\n"
           "    --device-pixels                    Capture native pixels and include presentation "
           "facts\n"
           "    --actions FILE                     Keep the specified input held during the "
           "snapshot\n"
           "  click --id CONTROL                  Click a visible control (or --x X --y Y)\n"
           "  scroll --id CONTROL --dy PIXELS      Wheel at a control; optional --dx PIXELS\n"
           "  copy-fields --ids JSON              Copy visible text inputs in order using the "
           "clipboard\n"
           "  type --id CONTROL --text TEXT        Replace focused input using real keyboard "
           "events\n"
           "  highlight --id CONTROL              Outline a control; empty ID clears it\n"
           "  script --script FILE                Execute a JavaScript function body in the app "
           "page\n"
           "  actions --actions FILE              Execute pointer/key/wheel action sequences\n"
           "All input uses CSS viewport coordinates. Inspection never restarts the GUI.\n";
    return 0;
  }
  const std::string command = argv[1];
  const std::set<std::string> commands{"resize",      "layout", "snapshot",  "click",  "scroll",
                                       "copy-fields", "type",   "highlight", "script", "actions"};
  require(commands.contains(command), "Unknown GUI inspection command: " + command);
  Options options;
  const std::set<std::string> names{"--width", "--height", "--port",   "--out", "--id",
                                    "--ids",   "--x",      "--y",      "--dx",  "--dy",
                                    "--text",  "--script", "--actions"};
  bool device_pixels = false;
  for (int i = 2; i < argc; ++i) {
    if (std::string_view(argv[i]) == "--device-pixels") {
      require(command == "snapshot" && !device_pixels,
              "--device-pixels is valid once with snapshot");
      device_pixels = true;
      continue;
    }
    require(i + 1 < argc && names.contains(argv[i]),
            "Unknown or incomplete GUI inspector option: " + std::string(argv[i]));
    require(options.emplace(argv[i], argv[i + 1]).second,
            "Repeated GUI inspector option: " + std::string(argv[i]));
    ++i;
  }
  const auto port = number(options, "--port", 2828);
  require(port > 0 && port <= 65535, "Inspector port must be between 1 and 65535");
  Browser browser(static_cast<unsigned>(port));
  if (command == "resize") {
    const auto width = number(options, "--width"), height = number(options, "--height");
    require(width > 0 && height > 0 && width <= 8192 && height <= 8192 &&
                width * height <= 16 * 1024 * 1024,
            "resize requires --width and --height in 1–8192 (up to 16 megapixels)");
    std::cout << browser.call("resize", {{"width", width}, {"height", height}}).dump(2) << '\n';
    return 0;
  }
  if (command == "copy-fields") {
    require(options.contains("--ids"), "copy-fields requires --ids");
    std::cout << copy_fields(browser, json::parse(options.at("--ids"))).dump() << '\n';
    return 0;
  }
  if (command == "script") {
    require(options.contains("--script"), "script requires --script FILE");
    std::cout << browser.script(read_text(options.at("--script"))).dump(2) << '\n';
    return 0;
  }
  if (command == "actions") {
    require(options.contains("--actions"), "actions requires --actions FILE");
    browser.call("actions", read_json(options.at("--actions")));
  } else if (command == "highlight") {
    require(options.contains("--id"), "highlight requires --id CONTROL");
    auto result = browser.script(
        "const done=arguments[arguments.length-1]; "
        "window.mmltkInspector.highlight(arguments[0]).then(()=>done(null),e=>done({error:String(e)"
        "}));",
        json::array({options.at("--id")}), true);
    require(!result.is_object() || !result.contains("error"), result.dump());
  } else {
    if (command == "snapshot" && options.contains("--actions"))
      browser.call("actions", read_json(options.at("--actions")));
    auto layout = browser.layout(device_pixels);
    if (command == "layout") {
      std::cout << layout.dump(2) << '\n';
      return 0;
    }
    if (command == "snapshot") {
      const auto png = decode_png(
          browser.call("snapshot", {{"devicePixels", device_pixels}}).get<std::string>());
      const auto after = browser.layout(device_pixels);
      const bool stable = device_pixels ? layout == after
                                        : layout["revision"] == after["revision"] &&
                                              layout["nodes"] == after["nodes"] &&
                                              layout["viewport"] == after["viewport"];
      layout["captureStable"] = stable;
      const fs::path prefix =
          options.contains("--out") ? options.at("--out") : "build/validation/gui/snapshot";
      if (!prefix.parent_path().empty())
        fs::create_directories(prefix.parent_path());
      write_text(prefix.string() + ".png", png);
      write_json(prefix.string() + ".layout.json", layout);
      write_text(prefix.string() + ".html",
                 html_report(layout, prefix.filename().string() + ".png"));
      std::cout << json{{"png", prefix.string() + ".png"},
                        {"layout", prefix.string() + ".layout.json"},
                        {"report", prefix.string() + ".html"},
                        {"stable", layout["captureStable"]}}
                       .dump(2)
                << '\n';
      return 0;
    }
    const auto p = point(options, layout);
    if (command == "scroll") {
      browser.actions({{"type", "pointer"},
                       {"id", "inspector-pointer"},
                       {"actions", json::array({pointer_move(p)})}});
      browser.actions({{"type", "wheel"},
                       {"id", "inspector-wheel"},
                       {"actions", json::array({{{"type", "scroll"},
                                                 {"duration", 0},
                                                 {"origin", "viewport"},
                                                 {"x", p.first},
                                                 {"y", p.second},
                                                 {"deltaX", number(options, "--dx")},
                                                 {"deltaY", number(options, "--dy")}}})}});
    } else {
      click(browser, p);
      if (command == "type") {
        require(options.contains("--text"), "type requires --text TEXT");
        auto keys = json::array({{{"type", "keyDown"}, {"value", "\xee\x80\x89"}},
                                 {{"type", "keyDown"}, {"value", "a"}},
                                 {{"type", "keyUp"}, {"value", "a"}},
                                 {{"type", "keyUp"}, {"value", "\xee\x80\x89"}},
                                 {{"type", "keyDown"}, {"value", "\xee\x80\x83"}},
                                 {{"type", "keyUp"}, {"value", "\xee\x80\x83"}}});
        const auto& value = options.at("--text");
        for (std::size_t at = 0; at < value.size();) {
          const auto lead = static_cast<unsigned char>(value[at]);
          const std::size_t size = lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
          require(at + size <= value.size(), "Invalid UTF-8 text");
          const auto character = value.substr(at, size);
          keys.push_back({{"type", "keyDown"}, {"value", character}});
          keys.push_back({{"type", "keyUp"}, {"value", character}});
          at += size;
        }
        browser.actions(
            {{"type", "key"}, {"id", "inspector-keyboard"}, {"actions", std::move(keys)}});
      }
    }
  }
  std::cout << browser.layout().dump(2) << '\n';
  return 0;
}
}  // namespace

/// Report command failures on stderr and return status one, leaving the application running.
export int mmltk_tool_gui_inspect(int argc, char** argv) {
  try {
    return run(argc, argv);
  } catch (const std::exception& error) {
    std::cerr << "mmltk GUI inspector: " << error.what() << '\n';
    return 1;
  }
}
