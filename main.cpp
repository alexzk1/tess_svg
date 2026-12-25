#include "tess_svg/SvgParsers.h"
#include "tess_svg/SvgProcessor.h"
#include "tess_svg/idumper.h"
#include "tess_svg/processing_data.hpp"

#include <boost/filesystem.hpp> //NOLINT
#include <boost/filesystem/path.hpp>
#include <boost/program_options.hpp> //NOLINT
#include <boost/program_options/detail/parsers.hpp>
#include <boost/program_options/options_description.hpp>
#include <boost/program_options/value_semantic.hpp>
#include <boost/program_options/variables_map.hpp>

#include <cstddef>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <ostream>
#include <stdexcept>
#include <string>

extern float BEIZER_FLATNESS;
extern std::size_t ELLIPSE_POINTS;

int main(const int ac, const char *const *av)
{
    try
    {
        using namespace boost::program_options;
        using namespace boost::filesystem;

        // Declare a group of options that will be
        // allowed only on command line
        options_description generic("Options");
        generic.add_options()("help", "produce help message")(
          "input,i", value<std::string>(), "input file name, if not set - using stdin")(
          "output,o", value<std::string>(), "output file name, if not set - using stdout")(
          "preffix,p", value<std::string>(),
          "custom prefix of the generated constants names, otherwise tries to use filenames, then "
          "empty.")

          ("ignore-viewbox,V", "If set it will ignore viewBox attribute (do not clip by it).")

            ("bflatness", value<float>()->default_value(0.5f),
             "how many pixels rasterized beizer curve can differ from actual one.")

              ("epoints", value<int>()->default_value(1024),
               "amount of points on ellipse to use on rasterize "
               "(minimum 5: fewer segments cannot enclose an area)")

          // should be same options as below in map keys
          ("json,J", "output as JSON (packed)")

            ("prettyjson,P", "output as pretty JSON")

              ("lua,l", "output as Lua with local variables")

                ("lua-no-local,L", "output as Lua without local variables");

        variables_map vm;
        bool error_opts = false;
        try
        {
            if (ac < 2)
            {
                throw std::runtime_error("No options given.");
            }
            store(parse_command_line(ac, av, generic), vm);
            notify(vm);
            BEIZER_FLATNESS = vm["bflatness"].as<float>();
        }
        catch (...)
        {
            error_opts = true;
        }

        // --epoints is validated outside the catch-all above so the rejection reason
        // reaches stderr instead of being swallowed into a generic help dump. A ring with
        // fewer than kMinEllipsePoints segments cannot enclose an area (3 is a triangle),
        // and negative values would wrap around when assigned to the size_t global.
        if (!error_opts)
        {
            const int epoints = vm["epoints"].as<int>();
            if (epoints < SvgParsers::kMinEllipsePoints)
            {
                std::cerr << std::format("--epoints must be >= {} (a ring with fewer segments "
                                         "cannot enclose an area).",
                                         SvgParsers::kMinEllipsePoints)
                          << std::endl;
                error_opts = true;
            }
            else
            {
                ELLIPSE_POINTS = static_cast<std::size_t>(epoints);
            }
        }

        if (vm.count("help") || error_opts)
        {
            std::cerr << generic << "\n\n";
            std::cerr
              << "Warning! Source svg (image) files must assume that initial zero rotation of "
                 "Actor points to right --->>!!!!\n";
            std::cerr << "Note: output geometry is simplified to represent the primary exterior "
                         "boundary. Internal voids are stitched into the main contour with "
                         "zero-width bridges, so each entity is a single continuous loop whose "
                         "area and centroid stay exact (holes are not treated as solid) for "
                         "downstream mass/CoM computation, while staying compatible with 2D "
                         "physics engines and rendering primitives that require single-polygon "
                         "continuity.\n"
                      << "Note: <mask> references (mask=\"url(#id)\") are resolved geometrically: "
                         "hard black/white paints are exact (white keeps, black cuts - including "
                         "holes punched by the mask), soft paints (grays, partial opacity) are "
                         "thresholded at 50% effective luminance with a warning, strokes inside "
                         "masks are ignored.\n"
                      << std::endl;
            return (error_opts) ? 1 : 0;
        }

        const bool doViewBoxClipping = vm.count("ignore-viewbox") == 0;

        auto fn = (vm.count("input")) ? vm["input"].as<std::string>() : "";
        std::fstream inp;
        if (!fn.empty())
        {
            inp.open(fn, std::fstream::in);
        }
        std::istream &sptr = (fn.empty()) ? std::cin : inp;

        // wana use input file name as prefix
        const std::string prefix = (vm.count("prefix"))
                                     ? vm["prefix"].as<std::string>()
                                     : ((fn.empty()) ? "" : path(fn).stem().string());

        fn = (vm.count("output")) ? vm["output"].as<std::string>() : "";
        std::fstream out;
        if (!fn.empty())
        {
            out.open(fn, std::fstream::out);
        }
        std::ostream &optr = (fn.empty()) ? std::cout : out;

        SvgWorldTransformers transBuilder;

        // Clip, then Mask, then Union - order is important, as objects could have dedicated
        // personal clip/mask information which is lost on Union.
        transBuilder.addTransformer(&clipByDefsTransformer)
          .addTransformer(&maskElementsTransformer)
          .addTransformer(&unionElementsTransformer);

        const SvgWorld test(
          transBuilder.buildSurroundingPolygons(loadSvgWorld(sptr, doViewBoxClipping)));
        const std::map<std::string, std::function<IDumperPtr()>> factories = {
          // should be same "options" as above in menu
          {"json",
           [&] {
               return dumperFactory<JsonDumper>(optr, test, prefix, false);
           }},
          {"prettyjson",
           [&] {
               return dumperFactory<JsonDumper>(optr, test, prefix, true);
           }},
          {"lua",
           [&] {
               return dumperFactory<LuaDumper>(optr, test, prefix, true);
           }},
          {"lua-no-local",
           [&] {
               return dumperFactory<LuaDumper>(optr, test, prefix, false);
           }},
        };

        bool ok = false;
        for (const auto &kv : factories)
        {
            if (vm.count(kv.first))
            {
                kv.second();
                ok = true;
                break; // only 1 output lang at once can be
            }
        }
        if (!ok)
        {
            std::cerr << "You should specify exactly 1 output type." << std::endl
                      << generic << std::endl;
            return 1;
        }
    }
    catch (const std::exception &e)
    {
        const std::string name = ac > 0 && av[0] && av[0][0]
                                   ? std::filesystem::path(av[0]).filename().string()
                                   : PROJ_NAME;
        std::cerr << std::format("Error in {}: {}", name, e.what()) << std::endl;
        return 1;
    }
    return 0;
}
