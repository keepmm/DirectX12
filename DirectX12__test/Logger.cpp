#include "Logger.hpp"
#include <iostream>
#include "Engine/ThreadPool.hpp"

Logger* Logger::GetInstance()
{
    static Logger instance;
    return &instance;
}

void Logger::WriteLog(LogLevel level, const std::string& message)
{
    // 初期化がされていない場合これ以上処理しない
    if (!m_Init) return;
    std::lock_guard<std::mutex> lock(m_Mutex);

	std::string TimeStamp = GetCurrentTime();
	std::string LevelStr = GetLogLevelString(level);
    //std::string FullMessage = "[" + TimeStamp + "] [" + LevelStr + "] " + message;

    // 直前と同じレベルなら行を増やさずカウントして末尾の更新
    const bool isDup = !m_RecentLogs.empty() &&
        level == m_LastLogLevel &&
        message == m_LastRawMessage;

    if (isDup)
    {
        ++m_LastCount;
        std::string full = "[" + TimeStamp + "] [" + LevelStr + "] "
            + message + " (" + std::to_string(m_LastCount) + ")";
        m_RecentLogs.back() = full;
        return;                       // コンソール/ファイルへの重複出力は抑制（スパム防止）
    }

    // 新規メッセージ
    m_LastLogLevel = level;
    m_LastRawMessage = message;
    m_LastCount = 1;

    std::string FullMessage = "[" + TimeStamp + "] [" + LevelStr + "] " + message;
	m_RecentLogs.push_back(FullMessage);
    if(m_RecentLogs.size() > m_MaxRecentLogs)
    {
        m_RecentLogs.pop_front();
	}

    // コンソール出力
    if (m_ConsoleOutput)
    {
        // レベルに応じて色を変える(Windowsコンソール)
        HANDLE hConsole = GetStdHandle(STD_OUTPUT_HANDLE);
        switch (level)
        {
        case LogLevel::Info:
            SetConsoleTextAttribute(hConsole, FOREGROUND_GREEN | FOREGROUND_INTENSITY);
            break;
        case LogLevel::Warning:
            SetConsoleTextAttribute(hConsole, FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_INTENSITY);
            break;
        case LogLevel::Error:
            SetConsoleTextAttribute(hConsole, FOREGROUND_RED | FOREGROUND_INTENSITY);
            break;
        case LogLevel::Debug:
            SetConsoleTextAttribute(hConsole, FOREGROUND_BLUE | FOREGROUND_GREEN | FOREGROUND_INTENSITY);
            break;
        }

		std::cout << FullMessage << std::endl;
        // 色を元に戻す
		SetConsoleTextAttribute(hConsole, FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE);
    }

    // ファイル出力
    if(m_FileOutput && m_LogFile.is_open())
    {
        m_LogFile << FullMessage << std::endl;
		m_LogFile.flush(); // すぐに書き込む
	}
}

std::string Logger::GetCurrentTime() const
{
	using namespace std::chrono;

    // 現在時刻の取得
	const auto now = system_clock::now();
	// 時刻をtime_tに変換
	const std::time_t time = system_clock::to_time_t(now);

	// time_tをtm構造体に変換
    std::tm tm = {};
	localtime_s(&tm, &time);

	// tm構造体をフォーマットして文字列に変換
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
	return oss.str();
}

std::string Logger::GetLogLevelString(LogLevel level) const
{
	// ログレベルを文字列に変換
    switch (level)
    {
	case LogLevel::Info: return "INFO";
	case LogLevel::Warning: return "WARNING";
	case LogLevel::Error: return "ERROR";
	case LogLevel::Debug: return "DEBUG";
	default: return "UNKNOWN";
    }
}

void Logger::Init(const std::string& logFilePath)
{
    if (m_Init) return;

    if (m_FileOutput)
    {
        m_LogFile.open(logFilePath, std::ios::out | std::ios::trunc);
        if(m_LogFile.is_open())
        {
            m_LogFile << "=============================================================" << std::endl;
			m_LogFile << "Log Start: " << GetCurrentTime() << std::endl;
            m_LogFile << "=============================================================" << std::endl;
        }

        // デバッグビルド時はコンソールにも出力
#ifdef _DEBUG
        AllocConsole();
        FILE* fp;
		freopen_s(&fp, "CONOUT$", "w", stdout);
		freopen_s(&fp, "CONOUT$", "w", stderr);
		std::cout << "=============================================================" << std::endl;
        std::cout << "Log Start: " << GetCurrentTime() << std::endl;
		std::cout << "=============================================================" << std::endl;
#endif

		m_Init = true;
		LogInfo("Logger initialized. Log file: " + logFilePath);
    }
}

void Logger::ShutDown()
{
    if (!m_Init) return;

	LogInfo("Logger shutting down.");

    if (m_LogFile.is_open())
    {
        m_LogFile << "=============================================================" << std::endl;
		m_LogFile << "Log End: " << GetCurrentTime() << std::endl;
        m_LogFile << "=============================================================" << std::endl;
		m_LogFile.close();
    }
#ifdef _DEBUG
	FreeConsole();
#endif
	m_Init = false;
}

void Logger::LogHRESULT(HRESULT hr, const std::string& context)
{
    std::ostringstream oss;

	// HRESULTの値を16進数で表示
    oss << context << " (hr=0x" << std::hex << std::uppercase
        << static_cast<unsigned long>(hr) << ")";
    WriteLog(FAILED(hr) ? LogLevel::Error : LogLevel::Info, oss.str());
}

void Logger::LogInfo(const std::string& message)
{
	WriteLog(LogLevel::Info, message);
}

void Logger::LogWarning(const std::string& message)
{
	WriteLog(LogLevel::Warning, message);
}

void Logger::LogError(const std::string& message)
{
	WriteLog(LogLevel::Error, message);
}

void Logger::LogDebug(const std::string& message)
{
	WriteLog(LogLevel::Debug, message);
}

std::deque<std::string> Logger::GetRecentLogs() const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    return m_RecentLogs;
}

Logger::~Logger()
{
    ShutDown();
}

Logger::Logger()
    : m_LogFile(),
    m_ConsoleOutput(true),
    m_FileOutput(true),
    m_Init(false),
    m_RecentLogs(),
	m_MaxRecentLogs(200)
{

}
