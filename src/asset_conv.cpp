#include "stb/stb_image_write.h"

#include "nanosvg/nanosvg.h"
#include "nanosvg/nanosvgrast.h"

#include <memory>
#include <iostream>
#include <fstream>
#include <vector>
#include <queue>
#include <unordered_map>
#include <string>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <stdexcept>
#include <chrono>

namespace gif643 {

const size_t    BPP         = 4;    // Bytes per pixel
const float     ORG_WIDTH   = 48.0; // Original SVG image width in px.

using PNGDataVec = std::vector<char>;
using PNGDataPtr = std::shared_ptr<PNGDataVec>;

/// \brief Wraps callbacks from stbi_image_write
//
// Provides a static method to give to stbi_write_png_to_func (rawCallback),
// which will call with a void* pointer to the instance of PNGWriter.
// The actual processing should occur in callback(...).
//
// Usage (see stbi_write_png for w,h, BPP, image_data and stride parameters): 
//
//   PNGWriter writer;
//   writer(w, h, BPP, image_data, stride); // Will ultimately 
//                                          // call callback(data, len) and
//                                          // return when it's done.
//                                          // Throws if an error occured.
//
class PNGWriter
{
private:
    PNGDataPtr png_data_;

public:
    static void rawCallback(void* context, void* data, int len)
    {
        PNGWriter* writer = (PNGWriter*)context;
        writer->callback(data, len);
    }

    /// \brief Copies the PNG data in png_data_ when compression is done and
    ///        ready to write.
    ///
    /// Meant to be called by stbi_image_write_to_func as callback.
    /// NOTE: The given data array is deleted by the caller once callback is 
    /// finished.
    /// \param data Raw pointer to uint8 array.
    /// \param len  size of the data array.
    void callback(void* data, size_t len)
    {
        char* data_raw = static_cast<char *>(data);
        png_data_ = PNGDataPtr(new PNGDataVec(&data_raw[0], &data_raw[len]));
    }

    void operator()(size_t width,
                    size_t height,
                    size_t BPP,
                    const unsigned char* image_data,
                    size_t stride)
    {
            stbi_write_func* fun = PNGWriter::rawCallback;
            int r = stbi_write_png_to_func(fun, 
                                           this,
                                           width,
                                           height,
                                           BPP,
                                           &image_data[0],
                                           stride);

            if (r == 0) {
                throw std::runtime_error("Error in write_png_to_func");
            }
    }

    /// \brief Return a shared pointer to the compressed PNG data.
    PNGDataPtr getData()
    {
        return png_data_;
    }
};

/// \brief Task definition
///
/// fname_in:  The file to process (SVG format)
/// fname_out: Where to write the result in PNG.
/// size:      The size, in pixel, of the produced image.
///
/// NOTE: Assumes the input SVG is ORG_WIDTH wide (48px) and the result will be
/// square. Does not matter if it does not fit in the resulting image, it will //// simply be cropped.
struct TaskDef
{
    std::string fname_in;
    std::string fname_out; 
    int size;
};

/// \brief A class representing the processing of one SVG file to a PNG stream.
///
/// Not thread safe !
///
class TaskRunner
{
private:
    TaskDef task_def_;

public:
    TaskRunner(const TaskDef& task_def):
        task_def_(task_def)
    {
    }

    /// \brief Parses, rasterizes and compresses the input SVG into a PNG
    ///        stored in memory.
    ///
    /// Returns a shared pointer to the compressed PNG data, or nullptr if an
    /// error occured (an error message is then sent to stderr).
    PNGDataPtr run()
    {
        const std::string&  fname_in    = task_def_.fname_in;
        const size_t&       width       = task_def_.size; 
        const size_t&       height      = task_def_.size; 
        const size_t        stride      = width * BPP;
        const size_t        image_size  = height * stride;
        const float&        scale       = float(width) / ORG_WIDTH;

        std::cerr << "Running for "
                  << fname_in 
                  << "..." 
                  << std::endl;

        NSVGimage*          image_in        = nullptr;
        NSVGrasterizer*     rast            = nullptr;

        PNGDataPtr png_data;

        try {
            // Read the file ...
            image_in = nsvgParseFromFile(fname_in.c_str(), "px", 0);
            if (image_in == nullptr) {
                std::string msg = "Cannot parse '" + fname_in + "'.";
                throw std::runtime_error(msg.c_str());
            }

            // Raster it ...
            std::vector<unsigned char> image_data(image_size, 0);
            rast = nsvgCreateRasterizer();
            nsvgRasterize(rast,
                          image_in,
                          0,
                          0,
                          scale,
                          &image_data[0],
                          width,
                          height,
                          stride); 

            // Compress it ...
            PNGWriter writer;
            writer(width, height, BPP, &image_data[0], stride);
            png_data = writer.getData();
            
        } catch (const std::runtime_error& e) {
            std::cerr << "Exception while processing "
                      << fname_in
                      << ": "
                      << e.what()
                      << std::endl;
        }
        
        // Bring down ...
        nsvgDelete(image_in);
        nsvgDeleteRasterizer(rast);

        std::cerr << std::endl 
                  << "Done for "
                  << fname_in 
                  << "." 
                  << std::endl;

        return png_data;
    }
};

/// \brief Number of processing threads to use.
///
/// Reads the ASSET_CONV_THREADS environment variable. Falls back to the
/// number of hardware threads, or 1 if it cannot be determined.
int defaultNumThreads()
{
    unsigned int threads = std::thread::hardware_concurrency();
    if (threads == 0) {
        threads = 1;
    }

    const char* env = std::getenv("ASSET_CONV_THREADS");
    if (env != nullptr) {
        int value = std::atoi(env);
        if (value > 0) {
            threads = value;
        } else {
            std::cerr << "Warning: invalid ASSET_CONV_THREADS ('"
                      << env
                      << "'), using "
                      << threads
                      << " thread(s)."
                      << std::endl;
        }
    }

    return static_cast<int>(threads);
}

/// \brief A class that organizes the processing of SVG assets in PNG files.
///
/// Receives task definition as input and processes them, resulting in PNG 
/// files being written on disk.
///
/// Two main methods are offered: 
///  - parseAndRun(...): Parses a task definition string and immediately
///    processes the request. Blocking call.
///  - parseAndQueue(...): Parses a task definition string and put it at the
///    back of a queue for future processing. Returns immediately. If the 
///    definition is valid it will be processed in the future.
///
/// The tasks are processed concurrently by a pool of worker threads. The
/// queue and the PNG cache are protected by mutexes and a condition variable
/// is used to wake up idle workers instead of busy-waiting.
///
class Processor
{
private:
    // The tasks to run queue (FIFO), protected by queue_mutex_.
    std::queue<TaskDef> task_queue_;
    std::mutex          queue_mutex_;
    std::condition_variable queue_cv_;

    // The cache hash map. Keyed by "<fname_in>;<size>" since the produced PNG
    // only depends on those two. Values are shared so that several output
    // files can be written from a single compressed result.
    using PNGHashMap = std::unordered_map<std::string, PNGDataPtr>;
    PNGHashMap png_cache_;
    std::mutex cache_mutex_;

    bool should_run_;           // Used to signal the end of the processor to
                                // threads.

    std::vector<std::thread> queue_threads_;

public:
    /// \brief Default constructor.
    ///
    /// Creates background threads that monitors and processes the task queue.
    /// These threads are stopped and joined at the destruction of the instance.
    /// 
    /// \param n_threads: Number of threads (default: defaultNumThreads()).
    Processor(int n_threads = defaultNumThreads()):
        should_run_(true)
    {
        if (n_threads <= 0) {
            std::cerr << "Warning, incorrect number of threads ("
                      << n_threads
                      << "), setting to "
                      << defaultNumThreads()
                      << std::endl;
            n_threads = defaultNumThreads();
        }

        for (int i = 0; i < n_threads; ++i) {
            queue_threads_.push_back(
                std::thread(&Processor::processQueue, this)
            );
        }
    }

    ~Processor()
    {
        finish();
    }

    /// \brief Parse a task definition string and fills the references TaskDef
    ///        structure. Returns true if it's a success, false if a failure 
    ///        occured and the structure is not valid.
    bool parse(const std::string& line_org, TaskDef& def)
    {
        std::string line = line_org;
        std::vector<std::string> tokens;
            size_t pos;
            while ((pos = line.find(";")) != std::string::npos) {
                tokens.push_back(line.substr(0, pos));
                line.erase(0, pos + 1);
            }
            tokens.push_back(line);

            if (tokens.size() < 3) {
                std::cerr << "Error: Wrong line format: "
                        << line_org
                        << " (size: " << line_org.size() << ")."
                        << std::endl;
                return false;
            }

            const std::string& fname_in     = tokens[0];
            const std::string& fname_out    = tokens[1];
            const std::string& width_str    = tokens[2]; 

            int width = std::atoi(width_str.c_str());

            def = {
                fname_in,
                fname_out,
                width
            };

            return true;
    }

    /// \brief Tries to parse the given task definition and run it.
    ///
    /// The parsing method will output error messages if it is not valid. 
    /// Nothing occurs if it's the case.
    void parseAndRun(const std::string& line_org)
    {
        TaskDef def;
        if (parse(line_org, def)) {
            runTask(def);
        }
    }

    /// \brief Parse the task definition and put it in the processing queue.
    ///
    /// If the definition is invalid, error messages are sent to stderr and 
    /// nothing is queued.
    void parseAndQueue(const std::string& line_org)
    {
        TaskDef def;
        if (parse(line_org, def)) {
            std::cerr << "Queueing task '" << line_org << "'." << std::endl;
            {
                std::lock_guard<std::mutex> lock(queue_mutex_);
                task_queue_.push(def);
            }
            queue_cv_.notify_one();
        }
    }

    /// \brief Returns if the internal queue is empty (true) or not.
    bool queueEmpty()
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        return task_queue_.empty();
    }

    /// \brief Stops the worker threads.
    ///
    /// Signals the end of the input: no more tasks will be queued. The workers
    /// first drain the remaining tasks, then exit. All threads are joined.
    /// Safe to call more than once.
    void finish()
    {
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            should_run_ = false;
        }
        queue_cv_.notify_all();

        for (auto& qthread: queue_threads_) {
            if (qthread.joinable()) {
                qthread.join();
            }
        }
        queue_threads_.clear();
    }

private:
    /// \brief Processes one task, using the PNG cache.
    ///
    /// If the PNG for (fname_in, size) is already in the cache, it is reused
    /// instead of being rasterized again. In all cases the PNG is written to
    /// the requested output file.
    void runTask(const TaskDef& def)
    {
        const std::string cache_key = def.fname_in + ";" + std::to_string(def.size);

        PNGDataPtr png_data;

        {
            std::lock_guard<std::mutex> lock(cache_mutex_);
            PNGHashMap::const_iterator it = png_cache_.find(cache_key);
            if (it != png_cache_.end()) {
                png_data = it->second;
            }
        }

        if (png_data == nullptr) {
            TaskRunner runner(def);
            png_data = runner.run();
            if (png_data == nullptr) {
                return;
            }

            std::lock_guard<std::mutex> lock(cache_mutex_);
            png_cache_[cache_key] = png_data;
        } else {
            std::cerr << "Cache hit for '"
                      << def.fname_in
                      << "' (size "
                      << def.size
                      << "), skipping re-processing."
                      << std::endl;
        }

        std::ofstream file_out(def.fname_out, std::ofstream::binary);
        if (file_out.is_open()) {
            file_out.write(&(png_data->front()), png_data->size());
        } else {
            std::cerr << "Error: cannot open output file '"
                      << def.fname_out
                      << "'."
                      << std::endl;
        }
    }

    /// \brief Queue processing thread function.
    void processQueue()
    {
        while (true) {
            TaskDef task_def;
            {
                std::unique_lock<std::mutex> lock(queue_mutex_);
                queue_cv_.wait(lock, [this]() {
                    return !task_queue_.empty() || !should_run_;
                });

                // If the queue is empty, the predicate guarantees that
                // should_run_ is false: stop this worker.
                if (task_queue_.empty()) {
                    return;
                }

                task_def = task_queue_.front();
                task_queue_.pop();
            }
            runTask(task_def);
        }
    }
};

}

int main(int argc, char** argv)
{
    using namespace gif643;

    std::ifstream file_in;

    if (argc >= 2 && (strcmp(argv[1], "-") != 0)) {
        file_in.open(argv[1]);
        if (file_in.is_open()) {
            std::cin.rdbuf(file_in.rdbuf());
            std::cerr << "Using " << argv[1] << "..." << std::endl;
        } else {
            std::cerr   << "Error: Cannot open '"
                        << argv[1] 
                        << "', using stdin (press CTRL-D for EOF)." 
                        << std::endl;
        }
    } else {
        std::cerr << "Using stdin (press CTRL-D for EOF)." << std::endl;
    }

    Processor proc;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();

    while (!std::cin.eof()) {

        std::string line;

        std::getline(std::cin, line);
        if (!line.empty()) {
            proc.parseAndQueue(line);
        }
    }

    if (file_in.is_open()) {
        file_in.close();
    }

    // No more tasks will be pushed. Drain the queue and stop the workers.
    proc.finish();
    std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
    std::cerr << "Processing time: " << duration << " ms" << std::endl;
}
