#include "logger.h"

FILE* Logger::s_file = nullptr;
std::mutex Logger::s_mtx;
