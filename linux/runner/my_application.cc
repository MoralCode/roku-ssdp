#include "my_application.h"

#include <flutter_linux/flutter_linux.h>
#ifdef GDK_WINDOWING_X11
#include <gdk/gdkx.h>
#endif

#include "flutter/generated_plugin_registrant.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstring>
#include <set>
#include <string>
#include <vector>

struct _MyApplication {
  GtkApplication parent_instance;
  char** dart_entrypoint_arguments;
};

G_DEFINE_TYPE(MyApplication, my_application, GTK_TYPE_APPLICATION)

namespace {

constexpr const char* kSsdpChannelName = "com.example.roku_ssdp/ssdp";
constexpr const char* kCastChannelName = "com.example.roku_ssdp/cast";
constexpr const char* kGoogleTvChannelName = "com.example.roku_ssdp/google_tv";

std::vector<std::string> DiscoverRokuViaSsdp(std::string* error_out) {
  std::vector<std::string> results;

  const int sock = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (sock < 0) {
    if (error_out) *error_out = std::string("socket() failed: ") + std::strerror(errno);
    return results;
  }

  // Ensure socket is closed on all paths.
  struct SocketCloser {
    int fd;
    ~SocketCloser() { if (fd >= 0) ::close(fd); }
  } closer{sock};

  int reuse = 1;
  (void)::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

  // Bind to an ephemeral port so we can receive responses.
  sockaddr_in bind_addr {};
  bind_addr.sin_family = AF_INET;
  bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
  bind_addr.sin_port = htons(0);
  if (::bind(sock, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) < 0) {
    if (error_out) *error_out = std::string("bind() failed: ") + std::strerror(errno);
    return results;
  }

  // SSDP M-SEARCH request (CRLF line endings).
  const char* request =
      "M-SEARCH * HTTP/1.1\r\n"
      "HOST: 239.255.255.250:1900\r\n"
      "MAN: \"ssdp:discover\"\r\n"
      "ST: roku:ecp\r\n"
      "MX: 3\r\n"
      "\r\n";

  sockaddr_in dest {};
  dest.sin_family = AF_INET;
  dest.sin_port = htons(1900);
  if (::inet_pton(AF_INET, "239.255.255.250", &dest.sin_addr) != 1) {
    if (error_out) *error_out = "inet_pton() failed for multicast address";
    return results;
  }

  const ssize_t sent = ::sendto(sock,
                                request,
                                std::strlen(request),
                                0,
                                reinterpret_cast<sockaddr*>(&dest),
                                sizeof(dest));
  if (sent < 0) {
    if (error_out) *error_out = std::string("sendto() failed: ") + std::strerror(errno);
    return results;
  }

  std::set<std::string> discovered;
  const auto start = std::chrono::steady_clock::now();
  const auto timeout = std::chrono::seconds(5);

  while (std::chrono::steady_clock::now() - start < timeout) {
    pollfd pfd {};
    pfd.fd = sock;
    pfd.events = POLLIN;

    const int poll_rc = ::poll(&pfd, 1, 1000);
    if (poll_rc < 0) {
      if (errno == EINTR) continue;
      if (error_out) *error_out = std::string("poll() failed: ") + std::strerror(errno);
      break;
    }
    if (poll_rc == 0) {
      continue;  // timeout slice, keep waiting
    }
    if ((pfd.revents & POLLIN) == 0) {
      continue;
    }

    char buffer[4096];
    sockaddr_in from {};
    socklen_t from_len = sizeof(from);
    const ssize_t n = ::recvfrom(sock,
                                 buffer,
                                 sizeof(buffer) - 1,
                                 0,
                                 reinterpret_cast<sockaddr*>(&from),
                                 &from_len);
    if (n <= 0) {
      continue;
    }
    buffer[n] = '\0';

    std::string response(buffer);
    std::string lower = response;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    if (lower.find("roku:ecp") != std::string::npos || lower.find("roku") != std::string::npos) {
      char ip[INET_ADDRSTRLEN];
      if (::inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip)) != nullptr) {
        discovered.insert(std::string(ip));
      }
    }
  }

  results.assign(discovered.begin(), discovered.end());
  return results;
}

struct MethodCallResponseContext {
  FlMethodCall* method_call;
  std::vector<std::string> results;
  std::string error;
  std::string error_message;
  std::string error_details;
  bool has_error = false;
};

gboolean RespondSsdpOnMain(gpointer user_data) {
  auto* ctx = static_cast<MethodCallResponseContext*>(user_data);

  g_autoptr(GError) error = nullptr;
  if (ctx->has_error) {
    g_autoptr(FlMethodResponse) response = FL_METHOD_RESPONSE(
        fl_method_error_response_new(ctx->error.c_str(),
                                     ctx->error_message.c_str(),
                                     fl_value_new_string(ctx->error_details.c_str())));
    fl_method_call_respond(ctx->method_call, response, &error);
  } else {
    g_autoptr(FlValue) list = fl_value_new_list();
    for (const auto& ip : ctx->results) {
      fl_value_append_take(list, fl_value_new_string(ip.c_str()));
    }
    g_autoptr(FlMethodResponse) response =
        FL_METHOD_RESPONSE(fl_method_success_response_new(list));
    fl_method_call_respond(ctx->method_call, response, &error);
  }

  if (error != nullptr) {
    g_warning("Failed to respond to method call: %s", error->message);
  }

  g_object_unref(ctx->method_call);
  delete ctx;
  return G_SOURCE_REMOVE;
}

gpointer SsdpDiscoveryThread(gpointer user_data) {
  FlMethodCall* method_call = FL_METHOD_CALL(user_data);

  auto* ctx = new MethodCallResponseContext();
  ctx->method_call = method_call;  // already reffed by caller

  std::string err;
  ctx->results = DiscoverRokuViaSsdp(&err);
  if (!err.empty()) {
    ctx->has_error = false;  // Prefer empty list over throwing on desktop.
    // Keep details for debugging in case we flip to errors later.
    ctx->error = "DISCOVERY_ERROR";
    ctx->error_message = "Failed to discover Roku devices";
    ctx->error_details = err;
  }

  g_main_context_invoke(nullptr, RespondSsdpOnMain, ctx);
  return nullptr;
}

static void ssdp_method_call_handler(FlMethodChannel* channel,
                                     FlMethodCall* method_call,
                                     gpointer user_data) {
  (void)channel;
  (void)user_data;
  const gchar* method = fl_method_call_get_name(method_call);

  if (std::strcmp(method, "discoverRoku") == 0) {
    // Handle on a background thread to avoid blocking the UI thread.
    g_object_ref(method_call);
    g_thread_new("roku_ssdp_discovery", SsdpDiscoveryThread, method_call);
    return;
  }

  g_autoptr(GError) error = nullptr;
  g_autoptr(FlMethodResponse) response =
      FL_METHOD_RESPONSE(fl_method_not_implemented_response_new());
  fl_method_call_respond(method_call, response, &error);
  if (error != nullptr) {
    g_warning("Failed to send not-implemented response: %s", error->message);
  }
}

static void cast_method_call_handler(FlMethodChannel* channel,
                                     FlMethodCall* method_call,
                                     gpointer user_data) {
  (void)channel;
  (void)user_data;
  const gchar* method = fl_method_call_get_name(method_call);

  // Desktop stub: return an empty list rather than throwing MissingPluginException.
  if (std::strcmp(method, "discoverGoogleTv") == 0) {
    g_autoptr(GError) error = nullptr;
    g_autoptr(FlValue) list = fl_value_new_list();
    g_autoptr(FlMethodResponse) response =
        FL_METHOD_RESPONSE(fl_method_success_response_new(list));
    fl_method_call_respond(method_call, response, &error);
    if (error != nullptr) {
      g_warning("Failed to respond to discoverGoogleTv: %s", error->message);
    }
    return;
  }

  g_autoptr(GError) error = nullptr;
  g_autoptr(FlMethodResponse) response =
      FL_METHOD_RESPONSE(fl_method_not_implemented_response_new());
  fl_method_call_respond(method_call, response, &error);
}

static void google_tv_method_call_handler(FlMethodChannel* channel,
                                          FlMethodCall* method_call,
                                          gpointer user_data) {
  (void)channel;
  (void)user_data;
  const gchar* method = fl_method_call_get_name(method_call);

  // Desktop stub: return false so Dart can fall back to HTTP attempts.
  if (std::strcmp(method, "sendKeypress") == 0 || std::strcmp(method, "connectToDevice") == 0) {
    g_autoptr(GError) error = nullptr;
    g_autoptr(FlValue) value = fl_value_new_bool(false);
    g_autoptr(FlMethodResponse) response =
        FL_METHOD_RESPONSE(fl_method_success_response_new(value));
    fl_method_call_respond(method_call, response, &error);
    if (error != nullptr) {
      g_warning("Failed to respond to google_tv method: %s", error->message);
    }
    return;
  }

  g_autoptr(GError) error = nullptr;
  g_autoptr(FlMethodResponse) response =
      FL_METHOD_RESPONSE(fl_method_not_implemented_response_new());
  fl_method_call_respond(method_call, response, &error);
}

static void register_channel_handlers(FlView* view) {
  FlEngine* engine = fl_view_get_engine(view);
  FlBinaryMessenger* messenger = fl_engine_get_binary_messenger(engine);

  // Keep the codec alive for the lifetime of the view; channels may not take
  // ownership/ref of the codec.
  FlMethodCodec* codec = FL_METHOD_CODEC(fl_standard_method_codec_new());
  g_object_set_data_full(G_OBJECT(view), "roku_ssdp_method_codec", codec, g_object_unref);

  FlMethodChannel* ssdp_channel =
      fl_method_channel_new(messenger, kSsdpChannelName, FL_METHOD_CODEC(codec));
  fl_method_channel_set_method_call_handler(ssdp_channel, ssdp_method_call_handler, nullptr, nullptr);
  g_object_set_data_full(G_OBJECT(view), "roku_ssdp_ssdp_channel", g_object_ref(ssdp_channel), g_object_unref);

  FlMethodChannel* cast_channel =
      fl_method_channel_new(messenger, kCastChannelName, FL_METHOD_CODEC(codec));
  fl_method_channel_set_method_call_handler(cast_channel, cast_method_call_handler, nullptr, nullptr);
  g_object_set_data_full(G_OBJECT(view), "roku_ssdp_cast_channel", g_object_ref(cast_channel), g_object_unref);

  FlMethodChannel* google_tv_channel =
      fl_method_channel_new(messenger, kGoogleTvChannelName, FL_METHOD_CODEC(codec));
  fl_method_channel_set_method_call_handler(google_tv_channel, google_tv_method_call_handler, nullptr, nullptr);
  g_object_set_data_full(G_OBJECT(view), "roku_ssdp_google_tv_channel", g_object_ref(google_tv_channel), g_object_unref);

  g_object_unref(ssdp_channel);
  g_object_unref(cast_channel);
  g_object_unref(google_tv_channel);
}

}  // namespace

// Called when first Flutter frame received.
static void first_frame_cb(MyApplication* self, FlView *view)
{
  gtk_widget_show(gtk_widget_get_toplevel(GTK_WIDGET(view)));
}

// Implements GApplication::activate.
static void my_application_activate(GApplication* application) {
  MyApplication* self = MY_APPLICATION(application);
  GtkWindow* window =
      GTK_WINDOW(gtk_application_window_new(GTK_APPLICATION(application)));

  // Use a header bar when running in GNOME as this is the common style used
  // by applications and is the setup most users will be using (e.g. Ubuntu
  // desktop).
  // If running on X and not using GNOME then just use a traditional title bar
  // in case the window manager does more exotic layout, e.g. tiling.
  // If running on Wayland assume the header bar will work (may need changing
  // if future cases occur).
  gboolean use_header_bar = TRUE;
#ifdef GDK_WINDOWING_X11
  GdkScreen* screen = gtk_window_get_screen(window);
  if (GDK_IS_X11_SCREEN(screen)) {
    const gchar* wm_name = gdk_x11_screen_get_window_manager_name(screen);
    if (g_strcmp0(wm_name, "GNOME Shell") != 0) {
      use_header_bar = FALSE;
    }
  }
#endif
  if (use_header_bar) {
    GtkHeaderBar* header_bar = GTK_HEADER_BAR(gtk_header_bar_new());
    gtk_widget_show(GTK_WIDGET(header_bar));
    gtk_header_bar_set_title(header_bar, "roku_ssdp");
    gtk_header_bar_set_show_close_button(header_bar, TRUE);
    gtk_window_set_titlebar(window, GTK_WIDGET(header_bar));
  } else {
    gtk_window_set_title(window, "roku_ssdp");
  }

  gtk_window_set_default_size(window, 1280, 720);

  g_autoptr(FlDartProject) project = fl_dart_project_new();
  fl_dart_project_set_dart_entrypoint_arguments(project, self->dart_entrypoint_arguments);

  FlView* view = fl_view_new(project);
  GdkRGBA background_color;
  // Background defaults to black, override it here if necessary, e.g. #00000000 for transparent.
  gdk_rgba_parse(&background_color, "#000000");
  fl_view_set_background_color(view, &background_color);
  gtk_widget_show(GTK_WIDGET(view));
  gtk_container_add(GTK_CONTAINER(window), GTK_WIDGET(view));

  // Show the window when Flutter renders.
  // Requires the view to be realized so we can start rendering.
  g_signal_connect_swapped(view, "first-frame", G_CALLBACK(first_frame_cb), self);
  gtk_widget_realize(GTK_WIDGET(view));

  fl_register_plugins(FL_PLUGIN_REGISTRY(view));
  register_channel_handlers(view);

  gtk_widget_grab_focus(GTK_WIDGET(view));
}

// Implements GApplication::local_command_line.
static gboolean my_application_local_command_line(GApplication* application, gchar*** arguments, int* exit_status) {
  MyApplication* self = MY_APPLICATION(application);
  // Strip out the first argument as it is the binary name.
  self->dart_entrypoint_arguments = g_strdupv(*arguments + 1);

  g_autoptr(GError) error = nullptr;
  if (!g_application_register(application, nullptr, &error)) {
     g_warning("Failed to register: %s", error->message);
     *exit_status = 1;
     return TRUE;
  }

  g_application_activate(application);
  *exit_status = 0;

  return TRUE;
}

// Implements GApplication::startup.
static void my_application_startup(GApplication* application) {
  //MyApplication* self = MY_APPLICATION(object);

  // Perform any actions required at application startup.

  G_APPLICATION_CLASS(my_application_parent_class)->startup(application);
}

// Implements GApplication::shutdown.
static void my_application_shutdown(GApplication* application) {
  //MyApplication* self = MY_APPLICATION(object);

  // Perform any actions required at application shutdown.

  G_APPLICATION_CLASS(my_application_parent_class)->shutdown(application);
}

// Implements GObject::dispose.
static void my_application_dispose(GObject* object) {
  MyApplication* self = MY_APPLICATION(object);
  g_clear_pointer(&self->dart_entrypoint_arguments, g_strfreev);
  G_OBJECT_CLASS(my_application_parent_class)->dispose(object);
}

static void my_application_class_init(MyApplicationClass* klass) {
  G_APPLICATION_CLASS(klass)->activate = my_application_activate;
  G_APPLICATION_CLASS(klass)->local_command_line = my_application_local_command_line;
  G_APPLICATION_CLASS(klass)->startup = my_application_startup;
  G_APPLICATION_CLASS(klass)->shutdown = my_application_shutdown;
  G_OBJECT_CLASS(klass)->dispose = my_application_dispose;
}

static void my_application_init(MyApplication* self) {}

MyApplication* my_application_new() {
  // Set the program name to the application ID, which helps various systems
  // like GTK and desktop environments map this running application to its
  // corresponding .desktop file. This ensures better integration by allowing
  // the application to be recognized beyond its binary name.
  g_set_prgname(APPLICATION_ID);

  return MY_APPLICATION(g_object_new(my_application_get_type(),
                                     "application-id", APPLICATION_ID,
                                     "flags", G_APPLICATION_NON_UNIQUE,
                                     nullptr));
}
