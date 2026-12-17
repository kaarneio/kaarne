// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Brand.hpp"
#include "kaarne/ModelHost/Cli.hpp"

#include "kaarne/ModelHost/Detect.hpp"
#include "kaarne/ModelHost/Host.hpp"
#include "kaarne/ModelHost/Pull.hpp"

namespace kaarne::ModelHost
{
    std::optional<Verb> parse_verb(std::string_view word)
    {
        if (word == "detect")
            return Verb::Detect;
        if (word == "run")
            return Verb::Run;
        if (word == "status")
            return Verb::Status;
        if (word == "stop")
            return Verb::Stop;
        if (word == "register")
            return Verb::Register;
        if (word == "pull")
            return Verb::Pull;
        if (word == "serve")
            return Verb::Serve;
        if (word == "key")
            return Verb::Key;
        if (word == "rm")
            return Verb::Rm;
        return std::nullopt;
    }

    std::string_view verb_name(Verb verb)
    {
        switch (verb)
        {
            case Verb::Detect:
                return "detect";
            case Verb::Run:
                return "run";
            case Verb::Status:
                return "status";
            case Verb::Stop:
                return "stop";
            case Verb::Register:
                return "register";
            case Verb::Pull:
                return "pull";
            case Verb::Serve:
                return "serve";
            case Verb::Rm:
                return "rm";
            case Verb::Key:
                return "key";
        }
        return "";
    }

    const std::string& usage()
    {
        static const std::string text = "usage: " + Brand::brand_command("model-host <detect|run|status|stop> [<args>...]\n"
               "       ") + Brand::brand_command("model-host register --server <url> --token-env <NAME>\n"
               "       ") + Brand::brand_command("model-host pull <link> | pull --confirm <id> | pull --deny <id>\n"
               "       ") + Brand::brand_command("model-host serve <name> --kind ollama|llama-server --port P --context-tokens N [--runtime JSON] [--as S]\n"
               "       ") + Brand::brand_command("model-host rm <name> | rm --cancel <name> | rm --list\n"
               "       ") + Brand::brand_command("model-host key <name> [--rotate] [--config PATH]\n"
               "\n"
               "  detect    report the model servers found on this machine; changes nothing\n"
               "  run       start and keep up the model server this machine is set up for\n"
               "  status    show the model host's state\n"
               "  stop      stop the model host and the server it started\n"
               "  register  let a Kaarne server control this model host (the token is read from the variable NAME)\n"
               "  pull      download a model into the store through this device's Ollama, after a yes typed here\n"
               "  serve     add a server entry for a model of the store (downloads nothing)\n"
               "  rm        mark a model for deletion (the model host deletes it after 24 h); --cancel undoes, --list shows\n"
               "  key       show the key of a LAN llama-server entry (\"generateKey\": true) once; --rotate makes a new one\n");
        return text;
    }

    int run(const std::vector<std::string>& args, std::ostream& out, std::ostream& err)
    {
        if (args.empty())
        {
            err << usage();
            return 2;
        }
        const std::string& word = args.front();
        if (word == "help" || word == "--help" || word == "-h")
        {
            out << usage();
            return 0;
        }
        const auto verb = parse_verb(word);
        if (!verb)
        {
            err << Brand::brand_command("model-host: unknown verb \"") << word << "\"\n" << usage();
            return 2;
        }
        const std::vector<std::string> rest(args.begin() + 1, args.end());
        switch (*verb)
        {
            case Verb::Detect:
                return run_detect(rest, out, err);
            case Verb::Run:
                return run_host(rest, out, err);
            case Verb::Status:
                return run_status(rest, out, err);
            case Verb::Stop:
                return run_stop(rest, out, err);
            case Verb::Register:
                return run_register(rest, out, err);
            case Verb::Pull:
                return run_pull(rest, out, err);
            case Verb::Serve:
                return run_serve(rest, out, err);
            case Verb::Rm:
                return run_rm(rest, out, err);
            case Verb::Key:
                return run_key(rest, out, err);
        }
        return 2;
    }
} // namespace kaarne::ModelHost
