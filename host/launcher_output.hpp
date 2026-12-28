#pragma once

#include <mutex>
#include <string>
#include <string_view>

// One producer (pipe reader), one consumer (window thread). Keep raw bytes
// together until a line is complete, including UTF-8 split across reads. Every
// kind of line ending comes out as \n.
class c_launcher_output
{
public:
    void append(std::string_view bytes)
    {
        std::lock_guard lock(m_mutex);
        for (char ch : bytes)
        {
            if (ch == '\b')
            {
                // 7-Zip takes its progress back this way, with blanks in between.
                if (m_line.find_first_not_of(' ') != std::string::npos) { m_ready += m_line + '\n'; }
                m_line.clear();
            }
            else if (ch == '\r' || ch == '\n')
            {
                if (ch != '\n' || !m_after_cr)
                {
                    m_ready += m_line;
                    m_ready += '\n';
                    m_line.clear();
                }
                m_after_cr = ch == '\r';
            }
            else
            {
                m_after_cr = false;
                m_line += ch == '\0' ? ' ' : ch;
            }
        }
        trim(m_line);
        trim(m_ready);
    }

    std::string take(bool finished)
    {
        std::lock_guard lock(m_mutex);
        if (finished)
        {
            m_ready += m_line;
            m_line.clear();
            m_after_cr = false;
            trim(m_ready);
        }
        std::string result;
        result.swap(m_ready);
        return result;
    }

private:
    static void trim(std::string& text)
    {
        constexpr size_t limit = 64000;
        if (text.size() > limit)
        {
            size_t start = text.size() - limit;
            const auto end = text.find('\n', start);
            if (end != std::string::npos && end + 1 < text.size())
            {
                start = end + 1;
            }
            for (; start < text.size() && (text[start] & 0xc0) == 0x80; ++start)
            {
            }
            text.erase(0, start);
        }
    }

    std::mutex m_mutex;
    std::string m_ready, m_line;
    bool m_after_cr = false;
};
