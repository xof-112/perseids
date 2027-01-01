// Stand-in for the NT's preset JSON: a token list, strict about order.
#pragma once
#include <string>
#include <vector>

struct JsonToken
{
    char        kind; // { } [ ] n(ame) i(nt) s(tring)
    int         num = 0;
    std::string str;
    int         size = 0; // members / elements of { and [
};
struct JsonCursor
{
    std::vector<JsonToken>* doc;
    size_t                  at;
};
inline std::vector<JsonToken>& Doc(void* p) { return *static_cast<std::vector<JsonToken>*>(p); }
inline void JsonBegin(std::vector<JsonToken>& d) { d.push_back({'{'}); }
inline void JsonEnd(std::vector<JsonToken>& d)
{
    d.push_back({'}'});
    std::vector<size_t> open; // count children
    for(size_t i = 0; i < d.size(); ++i)
    {
        const char k = d[i].kind;
        if(k == '}' || k == ']')
        {
            open.pop_back();
            continue;
        }
        if(!open.empty() && (d[open.back()].kind == '{' ? k == 'n' : true))
            ++d[open.back()].size;
        if(k == '{' || k == '[')
            open.push_back(i);
    }
}
_NT_jsonStream::_NT_jsonStream(void* p) : refCon(p) {}
_NT_jsonStream::~_NT_jsonStream() {}
void _NT_jsonStream::openArray() { Doc(refCon).push_back({'['}); }
void _NT_jsonStream::closeArray() { Doc(refCon).push_back({']'}); }
void _NT_jsonStream::openObject() { Doc(refCon).push_back({'{'}); }
void _NT_jsonStream::closeObject() { Doc(refCon).push_back({'}'}); }
void _NT_jsonStream::addMemberName(const char* s) { Doc(refCon).push_back({'n', 0, s}); }
void _NT_jsonStream::addNumber(int v) { Doc(refCon).push_back({'i', v}); }
void _NT_jsonStream::addString(const char* s) { Doc(refCon).push_back({'s', 0, s}); }

_NT_jsonParse::_NT_jsonParse(void* p, int k) : refCon(p), i(k) {}
_NT_jsonParse::~_NT_jsonParse() {}
inline JsonToken& Next(void* p)
{
    JsonCursor& c = *static_cast<JsonCursor*>(p);
    while((*c.doc)[c.at].kind == ']' || (*c.doc)[c.at].kind == '}')
        ++c.at; // closers carry no information for the reader
    return (*c.doc)[c.at];
}
inline bool Take(void* p, char kind)
{
    if(Next(p).kind != kind)
        return false;
    ++static_cast<JsonCursor*>(p)->at;
    return true;
}
bool _NT_jsonParse::numberOfArrayElements(int& n)
{
    n = Next(refCon).size;
    return Take(refCon, '[');
}
bool _NT_jsonParse::numberOfObjectMembers(int& n)
{
    n = Next(refCon).size;
    return Take(refCon, '{');
}
bool _NT_jsonParse::matchName(const char* s)
{
    return Next(refCon).str == s && Take(refCon, 'n');
}
bool _NT_jsonParse::number(int& v)
{
    v = Next(refCon).num;
    return Take(refCon, 'i');
}
bool _NT_jsonParse::skipMember()
{
    if(!Take(refCon, 'n'))
        return false;
    JsonCursor& c     = *static_cast<JsonCursor*>(refCon);
    int         depth = 0;
    do
    {
        const char k = (*c.doc)[c.at++].kind;
        depth += k == '{' || k == '[';
        depth -= k == '}' || k == ']';
    } while(depth > 0);
    return true;
}
