#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "recording_config.hpp"

// Metavision HAL headers
#include <metavision/hal/device/device.h>
#include <metavision/hal/device/device_discovery.h>
#include <metavision/hal/facilities/i_events_stream.h>
#include <metavision/hal/facilities/i_geometry.h>
#include <metavision/hal/utils/device_config.h>

#ifdef __linux__
#include <cstdint>
#include <dirent.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace {

constexpr float MASK_WARMUP_SEC = 5.0f; // Sensor stabilization wait before applying mask

volatile std::sig_atomic_t g_interrupted = 0;

void handle_signal(int /*sig*/)
{
  g_interrupted = 1;
}

void setup_signal_handlers()
{
#ifdef __linux__
  struct sigaction sa
  {
  };
  sa.sa_handler = handle_signal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0; // Do not set SA_RESTART so getline() returns on SIGINT/SIGTERM
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
#else
  std::signal(SIGINT, handle_signal);
  std::signal(SIGTERM, handle_signal);
#endif
}

// ============================================================
// V4L2 pixel mask structures for GenX320
// (Matching Prophesee driver definitions)
// ============================================================
#ifdef __linux__

struct PixelRow
{
  bool dirty;
  // 3 bytes padding inserted automatically before vectors
  uint32_t vectors[10]; // 320 bits = 32 bits * 10
};

struct PixelGrid
{
  uint32_t width;
  uint32_t height;
  PixelRow rows[320];
};

// V4L2 control IDs (using unique names to avoid collision with kernel macros)
constexpr uint32_t PSEE_ROI_CLASS = 0x4000;
constexpr uint32_t PSEE_CID_ROI_CTRL = V4L2_CID_USER_BASE | PSEE_ROI_CLASS;
constexpr uint32_t GENX320_CID_ROI_PIXEL_ARRAY = PSEE_CID_ROI_CTRL + 8;

unsigned long make_iowr(unsigned char type, unsigned int nr, size_t size)
{
  return (3UL << 30) | (static_cast<unsigned long>(size) << 16) | (static_cast<unsigned long>(type) << 8) | nr;
}

/// Find the GenX320 sensor V4L2 sub-device path.
std::string find_sensor_subdev()
{
  const std::string base = "/sys/class/video4linux";
  DIR *dir = opendir(base.c_str());
  if (!dir)
  {
    return "";
  }

  struct dirent *entry;
  while ((entry = readdir(dir)) != nullptr)
  {
    std::string name_str(entry->d_name);
    if (name_str.find("v4l-subdev") == std::string::npos)
    {
      continue;
    }

    std::string name_path = base + "/" + name_str + "/name";
    std::ifstream ifs(name_path);
    if (!ifs.is_open())
    {
      continue;
    }

    std::string sensor_name;
    std::getline(ifs, sensor_name);
    ifs.close();

    std::string lower = sensor_name;
    for (auto &c : lower)
    {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }

    if (lower.find("genx320") != std::string::npos ||
        lower.find("psee") != std::string::npos ||
        lower.find("imx636") != std::string::npos)
    {
      closedir(dir);
      std::string dev_path = "/dev/" + name_str;
      std::cout << "[INFO] Discovered sensor subdevice: " << dev_path
                << " (" << sensor_name << ")" << std::endl;
      return dev_path;
    }
  }
  closedir(dir);
  return "";
}

/// Apply V4L2 pixel mask to disable hot pixels on the sensor.
bool apply_hotpixel_mask(const std::vector<std::pair<int, int>> &hot_pixels)
{
  std::string dev_path = find_sensor_subdev();
  if (dev_path.empty())
  {
    dev_path = "/dev/v4l-subdev0";
    std::cerr << "[WARN] Sensor subdevice not found. Falling back to: " << dev_path << std::endl;
  }

  // Build the pixel grid: all pixels active (bit=1), then clear hot pixel bits
  PixelGrid grid{};
  grid.width = 320;
  grid.height = 320;

  for (int y = 0; y < 320; ++y)
  {
    grid.rows[y].dirty = false;
    for (int x = 0; x < 10; ++x)
    {
      grid.rows[y].vectors[x] = 0xFFFFFFFF;
    }
  }

  int masked_count = 0;
  for (const auto &[px, py] : hot_pixels)
  {
    if (px < 0 || px >= 320 || py < 0 || py >= 320)
    {
      std::cerr << "[WARN] Hot pixel (" << px << ", " << py
                << ") is out of range [0, 320). Skipping." << std::endl;
      continue;
    }
    const int vector_idx = px / 32;
    const int bit_idx = px % 32;
    grid.rows[py].vectors[vector_idx] &= ~(1u << bit_idx);
    grid.rows[py].dirty = true;
    ++masked_count;
  }

  std::cout << "[INFO] Masking " << masked_count << " hot pixel(s) via V4L2." << std::endl;

  struct v4l2_ext_control ctrl{};
  ctrl.id = GENX320_CID_ROI_PIXEL_ARRAY;
  ctrl.size = sizeof(grid);
  ctrl.ptr = &grid;

  struct v4l2_ext_controls ctrls{};
  ctrls.which = 0;
  ctrls.count = 1;
  ctrls.controls = &ctrl;

  const unsigned long VIDIOC_S_EXT_CTRLS_CMD = make_iowr('V', 72, sizeof(ctrls));

  const int fd = open(dev_path.c_str(), O_RDWR);
  if (fd < 0)
  {
    std::cerr << "[ERROR] Failed to open V4L2 device: " << dev_path
              << " (errno=" << errno << ")" << std::endl;
    return false;
  }

  const int ret = ioctl(fd, VIDIOC_S_EXT_CTRLS_CMD, &ctrls);
  close(fd);

  if (ret < 0)
  {
    std::cerr << "[ERROR] V4L2 ioctl VIDIOC_S_EXT_CTRLS failed (errno=" << errno << ")." << std::endl;
    return false;
  }

  std::cout << "[INFO] Hot pixel mask applied successfully." << std::endl;
  return true;
}

// ============================================================
// Hot pixel JSON loader (minimal hand-written parser)
// ============================================================

/// Parse config/hot_pixels.json and extract (x, y) pairs.
bool load_hot_pixels(const std::string &path, std::vector<std::pair<int, int>> &out)
{
  std::ifstream ifs(path);
  if (!ifs.is_open())
  {
    std::cerr << "[ERROR] Cannot open hot pixel config: " << path << std::endl;
    return false;
  }

  std::string content((std::istreambuf_iterator<char>(ifs)),
                      std::istreambuf_iterator<char>());
  ifs.close();

  out.clear();

  size_t pos = 0;
  while (pos < content.size())
  {
    pos = content.find('{', pos);
    if (pos == std::string::npos)
    {
      break;
    }

    const size_t end = content.find('}', pos);
    if (end == std::string::npos)
    {
      break;
    }

    const std::string obj = content.substr(pos, end - pos + 1);
    pos = end + 1;

    auto extract_int = [&](const std::string &key) -> std::pair<bool, int> {
      const std::string pattern = "\"" + key + "\"";
      size_t kp = obj.find(pattern);
      if (kp == std::string::npos)
      {
        return {false, 0};
      }
      kp += pattern.size();
      while (kp < obj.size() &&
             (obj[kp] == ' ' || obj[kp] == ':' || obj[kp] == '\t' || obj[kp] == '\n' || obj[kp] == '\r'))
      {
        ++kp;
      }
      if (kp >= obj.size())
      {
        return {false, 0};
      }
      char *endp = nullptr;
      const long val = std::strtol(obj.c_str() + kp, &endp, 10);
      if (endp == obj.c_str() + kp)
      {
        return {false, 0};
      }
      return {true, static_cast<int>(val)};
    };

    auto [xok, xv] = extract_int("x");
    auto [yok, yv] = extract_int("y");

    if (xok && yok)
    {
      out.emplace_back(xv, yv);
    }
  }

  std::cout << "[INFO] Loaded " << out.size() << " hot pixel(s) from: " << path << std::endl;
  return !out.empty() || content.find("\"hot_pixels\"") != std::string::npos;
}

#endif // __linux__

std::string trim_whitespace(const std::string &str)
{
  const auto first = std::find_if_not(str.begin(), str.end(), [](unsigned char ch) {
    return std::isspace(ch) != 0;
  });
  if (first == str.end())
  {
    return "";
  }
  const auto last = std::find_if_not(str.rbegin(), str.rend(), [](unsigned char ch) {
    return std::isspace(ch) != 0;
  }).base();
  return std::string(first, last);
}

void flush_stdin_if_tty()
{
#ifdef __linux__
  if (isatty(STDIN_FILENO))
  {
    tcflush(STDIN_FILENO, TCIFLUSH);
  }
#endif
}

enum class StatusBannerKind
{
  Success,
  Warning,
  Error,
};

bool should_use_color(bool is_stderr)
{
#ifdef __linux__
  if (isatty(is_stderr ? STDERR_FILENO : STDOUT_FILENO) == 0)
  {
    return false;
  }
  const char *no_color = std::getenv("NO_COLOR");
  if (no_color != nullptr && no_color[0] != '\0')
  {
    return false;
  }
  const char *term = std::getenv("TERM");
  if (term != nullptr && std::strcmp(term, "dumb") == 0)
  {
    return false;
  }
  return true;
#else
  (void)is_stderr;
  return false;
#endif
}

std::string truncate_for_display(const std::string &text, size_t max_len = 40)
{
  if (text.size() <= max_len)
  {
    return text;
  }
  if (max_len <= 3)
  {
    return text.substr(0, max_len);
  }
  return text.substr(0, max_len - 3) + "...";
}

void print_status_banner(std::ostream &os,
                         bool is_stderr,
                         StatusBannerKind kind,
                         const std::vector<std::string> &lines)
{
  static constexpr const char *kCircleIcon[5] = {
      "  #####  ",
      " ##   ## ",
      " ##   ## ",
      " ##   ## ",
      "  #####  ",
  };
  static constexpr const char *kCrossIcon[5] = {
      " ##   ## ",
      "  ## ##  ",
      "   ###   ",
      "  ## ##  ",
      " ##   ## ",
  };
  static constexpr const char *kDivider =
      "==============================";

  const char *const *icon = (kind == StatusBannerKind::Success) ? kCircleIcon : kCrossIcon;

  const char *color = "";
  const char *reset = "";
  if (should_use_color(is_stderr))
  {
    switch (kind)
    {
    case StatusBannerKind::Success:
      color = "\033[1;32m";
      break;
    case StatusBannerKind::Warning:
      color = "\033[1;33m";
      break;
    case StatusBannerKind::Error:
      color = "\033[1;31m";
      break;
    }
    reset = "\033[0m";
  }

  os << "\n\n"
     << color << kDivider << reset << '\n';
  for (size_t i = 0; i < 5; ++i)
  {
    os << color << icon[i] << reset;
    if (i < lines.size() && !lines[i].empty())
    {
      os << "   " << color << lines[i] << reset;
    }
    os << '\n';
  }
  os << color << kDivider << reset << std::endl;
}

void print_trial_header(long long trial_number, long long total_trials)
{
  const bool use_color = should_use_color(false);
  const char *green = use_color ? "\033[1;32m" : "";
  const char *reset = use_color ? "\033[0m" : "";

  if (total_trials > 0)
  {
    const std::string current_str = std::to_string(trial_number);
    const std::string total_str = std::to_string(total_trials);
    const size_t pad = (current_str.size() < total_str.size()) ? (total_str.size() - current_str.size()) : 0;
    std::cout << "\n==== " << std::string(pad, ' ') << green << current_str << "/" << total_str << reset << " ====\n";
  }
  else
  {
    std::cout << "\n==== " << green << trial_number << reset << " ====\n";
  }
}

void print_finish_banner()
{
  const bool use_color = should_use_color(false);
  const char *yellow = use_color ? "\033[1;33m" : "";
  const char *reset = use_color ? "\033[0m" : "";

  std::cout << "\n" << yellow << "==== FINISH ====" << reset << std::endl;
}

struct LastRecording
{
  std::filesystem::path path;
  std::string class_name;
  long long trial_number = 0;
};

bool execute_redo(std::optional<LastRecording> &last_recording, size_t &recorded_count)
{
  if (!last_recording.has_value())
  {
    print_status_banner(std::cout, false, StatusBannerKind::Warning, {
        "[WARN] No previous recording to redo.",
        "Only the immediately preceding capture",
        "in this session can be redone.",
    });
    return false;
  }

  const LastRecording prev = *last_recording;
  std::error_code rm_ec;
  const bool removed = std::filesystem::remove(prev.path, rm_ec);
  if (rm_ec)
  {
    print_status_banner(std::cerr, true, StatusBannerKind::Error, {
        "[ERROR] Redo FAILED!",
        "Could not delete previous file.",
        "File : " + prev.path.string(),
        "Reason: " + rm_ec.message(),
    });
    return false;
  }

  last_recording.reset();
  if (removed)
  {
    if (recorded_count > 0)
    {
      --recorded_count;
    }
    std::vector<std::string> redo_lines;
    redo_lines.emplace_back("[REDO] Deleted previous capture!");
    if (!prev.class_name.empty())
    {
      redo_lines.emplace_back("Class: " + prev.class_name);
    }
    redo_lines.emplace_back("File : " + prev.path.string());
    redo_lines.emplace_back("Returning to trial " + std::to_string(prev.trial_number) + ".");
    print_status_banner(std::cout, false, StatusBannerKind::Warning, redo_lines);
  }
  else
  {
    std::vector<std::string> redo_lines;
    redo_lines.emplace_back("[REDO] Previous file already missing.");
    redo_lines.emplace_back("File : " + prev.path.string());
    redo_lines.emplace_back("Returning to trial " + std::to_string(prev.trial_number) + ".");
    print_status_banner(std::cout, false, StatusBannerKind::Warning, redo_lines);
  }
  return true;
}

void print_usage(const char *prog)
{
  std::cout << "Usage: " << prog << " [OPTIONS]\n"
            << "\n"
            << "Interactive continuous RAW event recorder.\n"
            << "Keeps the camera open and saves files in class rotation\n"
            << "(e.g. disgust_000.raw -> happiness_000.raw -> ... -> disgust_001.raw)\n"
            << "according to config/recording_config.json, or sequentially (000.raw, 001.raw, ...)\n"
            << "if no classes are configured.\n"
            << "If config/hot_pixels.json is found (Linux), waits " << MASK_WARMUP_SEC
            << "s at startup, applies\n"
            << "the hot pixel mask once via V4L2, and clears it on exit.\n"
            << "\n"
            << "Options:\n"
            << "  -t, --time <seconds>     Recording duration per capture in seconds (default: 2.5)\n"
            << "  -d, --dir <directory>    Output directory for .raw files (default: .)\n"
            << "  -c, --config <path>      Path to recording config JSON (default: config/recording_config.json)\n"
            << "  -h, --help               Show this help message\n"
            << "\n"
            << "Controls while running:\n"
            << "  Enter                    Start recording the next .raw file\n"
            << "  / + Enter                Delete the previous .raw file and redo that trial\n"
            << "  q + Enter / Ctrl+C       Clear mask (if applied), stop camera, and exit\n"
            << std::endl;
}

} // namespace

int main(int argc, char *argv[])
{
  float recording_duration = 2.5f;
  std::filesystem::path output_dir = ".";
  std::string recording_config_arg;

  // ---- Parse command-line arguments ----
  for (int i = 1; i < argc; ++i)
  {
    if (std::strcmp(argv[i], "-t") == 0 || std::strcmp(argv[i], "--time") == 0)
    {
      if (i + 1 >= argc)
      {
        std::cerr << "Missing value for -t/--time option." << std::endl;
        return 1;
      }
      char *end_ptr = nullptr;
      recording_duration = std::strtof(argv[++i], &end_ptr);
      if (end_ptr == argv[i] || *end_ptr != '\0' || !std::isfinite(recording_duration) || recording_duration <= 0.0f)
      {
        std::cerr << "Invalid duration: '" << argv[i]
                  << "'. Please provide a positive number in seconds." << std::endl;
        return 1;
      }
    }
    else if (std::strcmp(argv[i], "-d") == 0 || std::strcmp(argv[i], "--dir") == 0)
    {
      if (i + 1 >= argc)
      {
        std::cerr << "Missing value for -d/--dir option." << std::endl;
        return 1;
      }
      output_dir = argv[++i];
    }
    else if (std::strcmp(argv[i], "-c") == 0 || std::strcmp(argv[i], "--config") == 0)
    {
      if (i + 1 >= argc)
      {
        std::cerr << "Missing value for -c/--config option." << std::endl;
        return 1;
      }
      recording_config_arg = argv[++i];
    }
    else if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0)
    {
      print_usage(argv[0]);
      return 0;
    }
    else if (argv[i][0] == '-')
    {
      std::cerr << "Unknown option: '" << argv[i] << "'. Use -h for help." << std::endl;
      return 1;
    }
    else
    {
      std::cerr << "Unexpected positional argument: '" << argv[i] << "'. Use -h for help." << std::endl;
      return 1;
    }
  }

  // ---- Load recording configuration ----
  event_recorder::RecordingConfig recording_config;
  std::string recording_config_path;
  if (!recording_config_arg.empty())
  {
    recording_config_path = recording_config_arg;
    std::string cfg_error;
    if (!event_recorder::load_recording_config(recording_config_path, recording_config, cfg_error))
    {
      std::cerr << "[ERROR] Failed to load recording config '" << recording_config_path
                << "': " << cfg_error << std::endl;
      return 1;
    }
  }
  else
  {
    recording_config_path = event_recorder::resolve_config_file(argv[0], "recording_config.json");
    if (!recording_config_path.empty())
    {
      std::string cfg_error;
      if (!event_recorder::load_recording_config(recording_config_path, recording_config, cfg_error))
      {
        std::cerr << "[ERROR] Failed to load recording config '" << recording_config_path
                  << "': " << cfg_error << std::endl;
        return 1;
      }
    }
    else
    {
      std::cerr << "[WARN] Recording config not found (config/recording_config.json). "
                << "Using sequential numeric naming (000.raw, 001.raw, ...)." << std::endl;
    }
  }

  // ---- Prepare output directory ----
  std::error_code dir_ec;
  if (!std::filesystem::exists(output_dir, dir_ec))
  {
    if (dir_ec || !std::filesystem::create_directories(output_dir, dir_ec))
    {
      std::cerr << "[ERROR] Failed to create output directory: " << output_dir
                << (dir_ec ? " (" + dir_ec.message() + ")" : "") << std::endl;
      return 1;
    }
    std::cout << "[INFO] Created output directory: " << output_dir << std::endl;
  }
  else if (!std::filesystem::is_directory(output_dir, dir_ec))
  {
    std::cerr << "[ERROR] Output path exists and is not a directory: " << output_dir << std::endl;
    return 1;
  }

  setup_signal_handlers();

  // ---- 1. Open device via Metavision HAL ----
  std::cout << "[INFO] Opening camera via Metavision HAL..." << std::endl;
  Metavision::DeviceConfig device_config;
  device_config.enable_biases_range_check_bypass(true);

  std::unique_ptr<Metavision::Device> device;
  try
  {
    device = Metavision::DeviceDiscovery::open("", device_config);
  }
  catch (const std::exception &e)
  {
    std::cerr << "[ERROR] Exception during device discovery: " << e.what() << std::endl;
    return 1;
  }

  if (!device)
  {
    std::cerr << "[ERROR] Failed to open camera via Metavision HAL." << std::endl;
    return 1;
  }
  std::cout << "[INFO] Camera successfully opened via HAL." << std::endl;

  auto *i_events_stream = device->get_facility<Metavision::I_EventsStream>();
  auto *i_geometry = device->get_facility<Metavision::I_Geometry>();

  if (!i_events_stream)
  {
    std::cerr << "[ERROR] I_EventsStream facility not available." << std::endl;
    return 1;
  }

  const int sensor_width = i_geometry ? i_geometry->get_width() : 320;
  const int sensor_height = i_geometry ? i_geometry->get_height() : 320;
  std::cout << "[INFO] Sensor geometry: " << sensor_width << " x " << sensor_height << std::endl;
  std::cout << "[INFO] Output directory: " << output_dir << std::endl;
  std::cout << "[INFO] Duration per capture: " << recording_duration << "s" << std::endl;
  if (!recording_config_path.empty())
  {
    std::cout << "[INFO] Recording config: " << recording_config_path << std::endl;
  }
  if (!recording_config.classes.empty())
  {
    std::cout << "[INFO] Class rotation (" << recording_config.classes.size() << " classes): ";
    for (size_t i = 0; i < recording_config.classes.size(); ++i)
    {
      if (i > 0)
      {
        std::cout << " -> ";
      }
      std::cout << recording_config.classes[i];
    }
    std::cout << std::endl;
  }
  else
  {
    std::cout << "[INFO] Naming mode: sequential numeric (digits="
              << recording_config.index_digits << ", start=" << recording_config.start_index << ")" << std::endl;
  }
  if (recording_config.total_trials > 0)
  {
    std::cout << "[INFO] Total trials: " << recording_config.total_trials << std::endl;
  }

  // ---- 2. Load hot pixel mask configuration ----
#ifndef __linux__
  std::cerr << "[WARN] Hot pixel masking is only supported on Linux (V4L2)." << std::endl;
#else
  std::vector<std::pair<int, int>> hot_pixels;
  const std::string config_path = event_recorder::resolve_config_file(argv[0], "hot_pixels.json");
  if (!config_path.empty())
  {
    if (load_hot_pixels(config_path, hot_pixels))
    {
      if (hot_pixels.empty())
      {
        std::cout << "[INFO] Hot pixel config loaded, but it is empty. Recording without mask." << std::endl;
      }
    }
    else
    {
      std::cerr << "[WARN] Failed to load hot pixel data from: " << config_path
                << ". Recording without mask." << std::endl;
      hot_pixels.clear();
    }
  }
  else
  {
    std::cerr << "[WARN] Hot pixel config not found (config/hot_pixels.json). "
              << "Recording will proceed without hot pixel mask." << std::endl;
  }
#endif

  // ---- 3. Start event stream and background buffer consumer ----
  i_events_stream->start();

  std::atomic<bool> stop_stream{false};
  std::atomic<bool> stream_error{false};

  std::thread stream_thread([&]() {
    while (!stop_stream.load())
    {
      const short status = i_events_stream->poll_buffer();
      if (status < 0)
      {
        std::cerr << "\n[WARN] Event stream ended unexpectedly (poll returned " << status << ")." << std::endl;
        stream_error.store(true);
        break;
      }
      if (status > 0)
      {
        // Drain buffers continuously; when log_raw_data() is active, this writes to the RAW file.
        i_events_stream->get_latest_raw_data();
      }
      else
      {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
  });

  // ---- 4. Startup sensor stabilization and one-time hot pixel mask apply ----
  bool mask_applied = false;
#ifdef __linux__
  if (!hot_pixels.empty())
  {
    std::cout << "[INFO] Waiting " << MASK_WARMUP_SEC
              << "s for sensor stabilization before applying hot pixel mask..." << std::endl;
    const auto warmup_start = std::chrono::steady_clock::now();
    const auto warmup_duration = std::chrono::duration<float>(MASK_WARMUP_SEC);

    while (!g_interrupted && !stream_error.load())
    {
      const auto elapsed = std::chrono::steady_clock::now() - warmup_start;
      if (elapsed >= warmup_duration)
      {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    if (!g_interrupted && !stream_error.load())
    {
      mask_applied = apply_hotpixel_mask(hot_pixels);
      if (!mask_applied)
      {
        std::cerr << "[WARN] Continuing without hot pixel mask." << std::endl;
      }
    }
  }
#endif

  // ---- 5. Interactive continuous recording loop ----
  size_t recorded_count = 0;
  std::optional<LastRecording> last_recording;
  bool finish_banner_shown = false;
  const auto target_duration = std::chrono::duration<float>(recording_duration);

  while (!g_interrupted && !stream_error.load())
  {
    const event_recorder::RecordingTarget preview_target =
        event_recorder::get_next_recording_target(output_dir, recording_config);
    const bool trials_completed =
        (recording_config.total_trials > 0 && preview_target.trial_number > recording_config.total_trials);

    if (trials_completed)
    {
      if (!last_recording.has_value())
      {
        if (recorded_count == 0)
        {
          std::cout << "[INFO] Target total trials (" << recording_config.total_trials
                    << ") already reached." << std::endl;
        }
        print_finish_banner();
        break;
      }

      if (!finish_banner_shown)
      {
        print_finish_banner();
        finish_banner_shown = true;
      }
      flush_stdin_if_tty();

      std::cout << "[FINISH] All " << recording_config.total_trials
                << " trial(s) completed | 'q' + Enter: quit | '/' + Enter: redo "
                << std::flush;

      std::string line;
      if (!std::getline(std::cin, line))
      {
        if (g_interrupted)
        {
          std::cout << "\n[INFO] Interrupted." << std::endl;
        }
        else
        {
          std::cout << "\n[INFO] Input stream closed. Exiting." << std::endl;
        }
        break;
      }

      if (g_interrupted || stream_error.load())
      {
        break;
      }

      const std::string cmd = trim_whitespace(line);
      if (cmd == "q" || cmd == "Q")
      {
        break;
      }
      if (cmd == "/")
      {
        if (execute_redo(last_recording, recorded_count))
        {
          finish_banner_shown = false;
        }
        continue;
      }
      if (cmd.empty())
      {
        print_status_banner(std::cout, false, StatusBannerKind::Warning, {
            "[WARN] All trials are already completed.",
            "Press 'q' + Enter to quit,",
            "or '/' + Enter to redo the last capture.",
        });
        continue;
      }
      print_status_banner(std::cout, false, StatusBannerKind::Warning, {
          "[WARN] Unknown input: '" + truncate_for_display(cmd) + "'",
          "Press 'q' + Enter to quit,",
          "or '/' + Enter to redo the last capture.",
      });
      continue;
    }

    finish_banner_shown = false;
    flush_stdin_if_tty();

    print_trial_header(preview_target.trial_number, recording_config.total_trials);
    std::cout << "[READY] Next: " << preview_target.path.string()
              << " | Press Enter to record (" << recording_duration << "s)";
    if (last_recording.has_value())
    {
      std::cout << " | '/' + Enter: redo";
    }
    std::cout << " " << std::flush;

    std::string line;
    if (!std::getline(std::cin, line))
    {
      if (g_interrupted)
      {
        std::cout << "\n[INFO] Interrupted." << std::endl;
      }
      else
      {
        std::cout << "\n[INFO] Input stream closed. Exiting." << std::endl;
      }
      break;
    }

    if (g_interrupted || stream_error.load())
    {
      break;
    }

    const std::string cmd = trim_whitespace(line);
    if (cmd == "q" || cmd == "Q")
    {
      break;
    }
    if (cmd == "/")
    {
      execute_redo(last_recording, recorded_count);
      continue;
    }
    if (!cmd.empty())
    {
      print_status_banner(std::cout, false, StatusBannerKind::Warning, {
          "[WARN] Unknown input: '" + truncate_for_display(cmd) + "'",
          "Recording was NOT started.",
          "Press Enter to record,",
          "'/' + Enter to redo, or 'q' + Enter to quit.",
      });
      continue;
    }

    // Re-scan right before recording to ensure no existing file is overwritten
    const event_recorder::RecordingTarget target =
        event_recorder::get_next_recording_target(output_dir, recording_config);
    const std::filesystem::path &output_path = target.path;
    if (!i_events_stream->log_raw_data(output_path.string()))
    {
      print_status_banner(std::cerr, true, StatusBannerKind::Error, {
          "[ERROR] Recording FAILED!",
          "Failed to open RAW output file.",
          "File : " + output_path.string(),
          "Check disk space and permissions.",
      });
      continue;
    }

    if (target.class_count > 0)
    {
      std::cout << "[REC] Recording [" << target.class_name << "] "
                << output_path.string() << " (" << recording_duration << "s)..." << std::endl;
    }
    else
    {
      std::cout << "[REC] Recording " << output_path.string()
                << " (" << recording_duration << "s)..." << std::endl;
    }
    const auto rec_start = std::chrono::steady_clock::now();

    while (!g_interrupted && !stream_error.load())
    {
      const auto elapsed = std::chrono::steady_clock::now() - rec_start;
      if (elapsed >= target_duration)
      {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    i_events_stream->stop_log_raw_data();
    const bool interrupted = (g_interrupted != 0);
    const bool had_stream_error = stream_error.load();

    std::error_code size_ec;
    const auto file_size = std::filesystem::file_size(output_path, size_ec);
    const std::string size_str = !size_ec ? (std::to_string(file_size) + " bytes") : "unknown";

    if (had_stream_error)
    {
      print_status_banner(std::cerr, true, StatusBannerKind::Error, {
          "[ERROR] Recording FAILED (stream error)!",
          "File : " + output_path.string(),
          "Size : " + size_str + " (incomplete)",
          "Event stream ended unexpectedly.",
      });
      break;
    }

    if (interrupted)
    {
      print_status_banner(std::cerr, true, StatusBannerKind::Error, {
          "[ERROR] Recording INTERRUPTED!",
          "File : " + output_path.string(),
          "Size : " + size_str + " (incomplete)",
          "Stopped before target duration.",
          "Exiting...",
      });
      break;
    }

    if (size_ec || file_size == 0)
    {
      print_status_banner(std::cerr, true, StatusBannerKind::Error, {
          "[ERROR] Recording FAILED!",
          "File : " + output_path.string(),
          size_ec ? "Reason: Could not verify saved file." : "Size : 0 bytes (no data written)",
          "Please retry this capture.",
      });
      continue;
    }

    ++recorded_count;
    last_recording = LastRecording{output_path, target.class_name, target.trial_number};
    std::vector<std::string> done_lines;
    done_lines.emplace_back("[DONE] Saved!");
    if (target.class_count > 0)
    {
      done_lines.emplace_back("Class: " + target.class_name + " (" +
                              std::to_string(target.class_index + 1) + "/" +
                              std::to_string(target.class_count) + ")");
    }
    done_lines.emplace_back("File : " + output_path.string());
    done_lines.emplace_back("Size : " + std::to_string(file_size) + " bytes");
    done_lines.emplace_back("Count: " + std::to_string(recorded_count));
    print_status_banner(std::cout, false, StatusBannerKind::Success, done_lines);
  }

  // ---- 6. Clear mask on exit and stop stream ----
#ifdef __linux__
  if (mask_applied)
  {
    std::cout << "[INFO] Clearing hot pixel mask..." << std::endl;
    std::vector<std::pair<int, int>> empty_list;
    apply_hotpixel_mask(empty_list);
  }
#else
  (void)mask_applied;
#endif

  stop_stream.store(true);
  if (stream_thread.joinable())
  {
    stream_thread.join();
  }

  i_events_stream->stop_log_raw_data();
  i_events_stream->stop();

  std::cout << "[INFO] Exiting. Recorded " << recorded_count << " file(s)." << std::endl;
  return stream_error.load() ? 1 : 0;
}
