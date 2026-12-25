#include "tess_svg/GlDefs.h"
#include "tess_svg/SvgProcessor.h"
#include "tess_svg/processing_data.hpp"
#include "tests_utils.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <ios>
#include <iterator>
#include <limits>
#include <numbers>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

// Rasterization knobs shared with the engine pipeline (defined in tagdparser.cpp, normally set
// from main() CLI options).
extern float BEIZER_FLATNESS;      // NOLINT
extern std::size_t ELLIPSE_POINTS; // NOLINT

// Topological Simplification Note: To ensure compatibility with downstream processors (e.g., 2D
// physics engines), internal holes are stitched into the exterior boundary during tessellation
// with zero-width bridges. Each object is one continuous vertex array (weakly simple: the boundary
// touches itself along each slit). Because every bridge is traversed out and back, all
// Green's-theorem integrals (area, centroid, second moment) stay exact, so downstream mass/CoM
// computation keeps honoring the holes instead of treating them as solid.

namespace Test {

class SvgIntegrationTest : public ::testing::Test, public TestUtils
{
  protected:
    // Creates world without additional processing added, plain svg->finalize.
    SvgWorld createPureWorld(const std::string &svg_content)
    {
        std::stringstream ss(svg_content);
        return SvgWorldTransformers().buildSurroundingPolygons(loadSvgWorld(ss));
    }

    // Creates world out of <defs> tag which allows to use the same test functions.
    SvgWorld createWorldFromDefs(const std::string &svg_content)
    {
        std::stringstream ss(svg_content);
        SvgWorld tmp = loadSvgWorld(ss);
        return SvgWorldTransformers().buildSurroundingPolygons({
          .scene = std::move(tmp.defs),
          .defs = {},
        });
    }
};

TEST(MathUnitTest, PolygonShoelaceFormula)
{
    SCOPED_TRACE("Self test for the class TestUtils.");
    // 1. Квадрат 10x10 через Shoelace
    const Polyline square = {{0, 0}, {10, 0}, {10, 10}, {0, 10}};
    EXPECT_NEAR(TestUtils::calculatePolygonArea(square), 100.0, 1e-7);

    // 2. Треугольник (половина квадрата)
    const Polyline tri = {{0, 0}, {10, 0}, {0, 10}};
    EXPECT_NEAR(TestUtils::calculatePolygonArea(tri), 50.0, 1e-7);

    // 3. Сложный многоугольник (L-shape)
    const Polyline lShape = {{0, 0}, {2, 0}, {2, 1}, {1, 1}, {1, 2}, {0, 2}}; // Area = 3
    EXPECT_NEAR(TestUtils::calculatePolygonArea(lShape), 3.0, 1e-7);

    EXPECT_NEAR(TestUtils::calculateTotalLoopsArea({square}),
                TestUtils::calculatePolygonArea(square), 1e-7);
    EXPECT_NEAR(TestUtils::calculateTotalLoopsArea({square, tri, lShape}),
                TestUtils::calculatePolygonArea(square) + TestUtils::calculatePolygonArea(tri)
                  + TestUtils::calculatePolygonArea(lShape),
                1e-7);
}

TEST(MathUnitTest, HolesDetectorSelfCheck)
{
    SCOPED_TRACE("Validatating that TestUtils::hasHole() works properly.");

    struct Observation
    {
        bool holeBefore = false;
        bool holeAfter = false;
    };

    // Тестовые сценарии
    struct TestCase
    {
        std::string name;
        std::string svg;
        bool expectedHoleInInput; // Проверяем, что парсер увидел дырку в <path>
        bool singlePath;
    };

    static const std::vector<TestCase> cases = {
      // 1. Чистый квадрат: Нет дырки до -> Нет дырки после
      {"SolidSquare", R"svg(<svg><rect x="0" y="0" width="10" height="10"/></svg>)svg", false,
       false},

      // 2. Путь с дыркой: Есть дырка до (в <path>) -> Должна быть после Union
      {"PathWithHole",
       R"svg(<svg><path fill-rule="evenodd" d="M0,0 H10 V10 H0 Z M2,2 H8 V8 H2 Z"/></svg>)svg",
       true, true},

      // 3. Смешанный случай: Квадрат и треугольник.
      {"OverlappingShapesNoHole",
       R"svg(<svg><rect x="0" y="0" width="10" height="10"/><path d="M5,5 L15,5 L10,15 Z"/></svg>)svg",
       false, false}};

    for (const auto &tc : cases)
    {
        SCOPED_TRACE(tc.name);
        std::stringstream ss(tc.svg);

        Observation obs;
        const auto world = loadSvgWorld(ss); // Загружаем "сырой" мир из XML

        // --- ЗАПУСК КОНВЕЙЕРА С ПЕРЕХВАТОМ СОСТОЯНИЯ ---
        std::ignore =
          SvgWorldTransformers()
            // Шаг 1: Проверяем состояние сразу после парсинга (до Union)
            .addTransformer([&](SvgWorld &w) {
                if (TestUtils::hasHole(w))
                {
                    obs.holeBefore = true;
                }
            })
            // Шаг 2: Основная бизнес-логика трансформации
            .addTransformer(&unionElementsTransformer)
            // Шаг 3: Проверяем состояние после Union, но ДО тесселяции (в формате Loops)
            .addTransformer([&](SvgWorld &w) {
                if (TestUtils::hasHole(w))
                {
                    obs.holeAfter = true;
                }
            })
            // Завершаем построение и прогоняем через всё
            .buildSurroundingPolygons(world);

        // --- АНАЛИЗ РЕЗУЛЬТАТОВ ---

        // 1. Проверяем, правильно ли мы распознали дырку в самом SVG (на этапе парсинга)
        if (tc.singlePath)
        {
            EXPECT_EQ(obs.holeBefore, false) << "Single path prior unionElementsTransformer is not "
                                                "expected to be properly winding for test math.";
        }
        else
        {
            EXPECT_EQ(obs.holeBefore, tc.expectedHoleInInput)
              << "Parser/StageA failed to detect hole in input for " << tc.name;
        }

        // 2. ПРОВЕРКА ГЛАВНОГО: Не убил ли Union нашу топологию?
        if (tc.expectedHoleInInput)
        {
            EXPECT_TRUE(obs.holeAfter)
              << "Union transformation destroyed the topological hole! For " << tc.name;
        }
        else
        {
            EXPECT_FALSE(obs.holeAfter)
              << "Union transformation created a phantom hole! For " << tc.name;
        }
    }
}
TEST(MathUnitTest, AbsoluteTopologicalVerification)
{
    const std::string svg = R"svg(
        <svg>
            <!-- Объект с дыркой -->
            <path fill-rule="evenodd" d="M0,0 H10 V10 H0 Z M2,2 H8 V8 H2 Z"/>
        </svg>)svg";

    std::stringstream ss(svg);
    auto world = loadSvgWorld(ss);

    // Применяем весь пайплайн (Stage A + Stage B)
    unionElementsTransformer(world);

    for (const auto &group : world.scene)
    {
        for (const auto &element : group.elements)
        {
            if (std::holds_alternative<Loops>(element.data))
            {
                const auto &loops = std::get<Loops>(element.data);

                // 1. Проверка через вашу функцию (проверяем логику интерфейса)
                const bool detectedByFunction =
                  TestUtils::hasHole(world); // или локально для island

                // 2. ПРОВЕРКА МАТЕМАТИЧЕСКОЙ ИСТИНЫ (Независимый метод)
                double sumSignedArea = 0.0;
                double sumAbsArea = 0.0;

                for (const auto &loop : loops)
                {
                    // Важно: используем вашу функцию, которая считает знаковую площадь!
                    const double a = TestUtils::calculatePolygonArea(loop);
                    sumSignedArea += a;
                    sumAbsArea += std::abs(a);
                }

                // Проверка на наличие дырки через математическое различие
                const bool mathematicallyHasHole =
                  (std::abs(sumAbsArea - std::abs(sumSignedArea)) > 1e-4);

                // ВОТ ЗДЕСЬ ПРОИСХОДИТ НАСТОЯЩАЯ ПРОВЕРКА:
                // Мы проверяем, что наш "детектор" совпадает с математической реальностью.
                EXPECT_EQ(detectedByFunction, mathematicallyHasHole)
                  << "Divergence between hasHole() and mathematical area calculation!";

                // И дополнительно подтверждаем результат для конкретного случая (100 - 36 = 64?)
                EXPECT_NEAR(std::abs(sumSignedArea), 64.0, 1e-4); // Пример: 100 - 16
            }
        }
    }
}

// 1. Тест: Базовый примитив (проверка, что корень-контейнер <svg> не теряет детей)
TEST_F(SvgIntegrationTest, SinglePrimitiveAtRoot)
{
    const std::string svg = R"(<svg><rect x="0" y="0" width="10" height="20"/></svg>)";
    // Площадь должна быть 200
    EXPECT_NEAR(calculateTotalWorldArea(createPureWorld(svg)), 200.0, 1e-4);
}

// 2. Тест: Масштабирование группы (проверка накопления матриц)
TEST_F(SvgIntegrationTest, NestedScalingTransform)
{
    // Группа масштаба 2. Прямоугольник 10x10 станет 20x20 = 400 area
    const std::string svg = R"svg(
        <svg>
            <g transform="scale(2)">
                <rect x="0" y="0" width="10" height="10"/>
            </g>
        </svg>)svg";
    EXPECT_NEAR(calculateTotalWorldArea(createPureWorld(svg)), 400.0, 1e-4);
}

// 3. Тест: Сложная вложенность (Матрица: Translate -> Rotate -> Scale)
TEST_F(SvgIntegrationTest, DeeplyNestedTransformations)
{
    /*
       Логика:
       <g transform="translate(50, 50)">   -> Смещение
         <g transform="rotate(90)">        -> Поворот на месте (относительно родителя)
           <rect x="0" y="0" width="10" height="20"/>  -> Area = 200. Scale = 1.
         </g>
       </g>
    */
    const std::string svg = R"svg(
        <svg>
            <g transform="translate(50, 50)">
                <g transform="rotate(90)">
                    <rect x="0" y="0" width="10" height="20"/>
                </g>
            </g>
        </svg>)svg";
    // Площадь не должна измениться от поворота и переноса, только масштаб (который 1)
    EXPECT_NEAR(calculateTotalWorldArea(createPureWorld(svg)), 200.0, 1e-4);
}

TEST_F(SvgIntegrationTest, DeeplyNestedTransformationsScaled)
{
    // Проверяем масштаб и поворот одновременно
    const std::string svg = R"svg(
        <svg>
            <g transform="scale(2)">
                <g transform="rotate(90)">
                    <rect x="0" y="0" width="10" height= "20"/>
                </g>
            </g>
        </svg>)svg";
    // Area 200 * (scale 2)^2 = 800. Поворот не влияет на площадь.
    EXPECT_NEAR(TestUtils::calculateTotalWorldArea(createPureWorld(svg)), 800.0, 1e-4);
}

// 4. Тест: Комбинированный Scale + Translate (проверка порядка умножения матриц)
TEST_F(SvgIntegrationTest, ScaleAndTranslateOrder)
{
    /*
       Важно проверить порядок: M = M_parent * M_local
       Если parent=scale(2), child=translate(10):
       Точка (5,0) -> scale(2) -> (10,0) -> translate(10) -> (20,0).
    */
    const std::string svg = R"svg(
        <svg>
            <g transform="scale(2)">
                <rect x="5" y="0" width="10" height="10"/>
            </g>
        </svg>)svg";
    // rect (5,0) -> scale(2) -> (10,0). Размер остается 10x10, но координаты уплывают.
    // Площадь должна быть просто Area * Scale^2 = 100 * 4 = 400.
    EXPECT_NEAR(calculateTotalWorldArea(createPureWorld(svg)), 400.0, 1e-4);
}

// 5. Тест: Несколько групп на одном уровне (проверка независимости RecursionParameters)
TEST_F(SvgIntegrationTest, SiblingsIndependence)
{
    const std::string svg = R"svg(
        <svg>
            <g transform="scale(2)"> <rect x="0" y="0" width="10" height="10"/> </g>
            <g transform="scale(3)"> <rect x="0" y="0" width="5" height="5"/>   </g>
        </svg>)svg";
    // Group 1: area = 100 * 4 = 400
    // Group 2: area = 25 * 9 = 225
    // Total = 625
    EXPECT_NEAR(calculateTotalWorldArea(createPureWorld(svg)), 625.0, 1e-4);
}

TEST_F(SvgIntegrationTest, DefsSimpleShapes)
{
    const std::string svg =
      R"svg(<svg><defs><rect id="d1" width="10" height="20"/><circle cx="5" cy="5" r="5"/></defs></svg>)svg";

    // Rect: 10*20 = 200. Circle: pi * 5^2 approx 78.5398
    EXPECT_NEAR(calculateTotalWorldArea(createWorldFromDefs(svg)),
                200.0 + (std::numbers::pi * 25.0), 1e-2);
}

TEST_F(SvgIntegrationTest, DefsWithTransformations)
{
    const std::string svg = R"svg(
        <svg>
            <defs>
                <g transform="scale(2)">
                    <rect width="10" height="10"/> <!-- Area 100 -> 400 -->
                </g>
                <g transform="rotate(90) translate(5,0)">
                    <rect width="10" height= "5"/> <!-- Area 50. Rotate/Translate don't change area -->
                </g>
            </defs>
        </svg>)svg";

    // Ожидаем: (10*10 * 2^2) + (10*5) = 400 + 50 = 450
    EXPECT_NEAR(calculateTotalWorldArea(createWorldFromDefs(svg)), 450.0, 1e-4);
}

// 3. Тест: Изоляция трансформаций (Scene vs Defs)
TEST_F(SvgIntegrationTest, DefsIsolationFromScene)
{
    const std::string svg = R"svg(
        <svg>
            <!-- Группа в сцене масштабируется -->
            <g transform="scale(10)">
                <rect width="2" height="2"/> <!-- Area 4 -> 400 -->
            </g>
            <!-- Определения остаются маленькими и независимыми -->
            <defs>
                <rect id="d1" width="5" height="5"/> <!-- Area 25 -->
            </defs>
        </svg>)svg";

    // Проверяем, что масштаб сцены не "протек" в defs
    EXPECT_NEAR(calculateTotalWorldArea(createPureWorld(svg)), 400.0, 1e-4);
    EXPECT_NEAR(calculateTotalWorldArea(createWorldFromDefs(svg)), 25.0, 1e-4);
}

// 4. Тест: Глубокая вложенность внутри defs (проверка рекурсии)
TEST_F(SvgIntegrationTest, DeeplyNestedDefs)
{
    const std::string svg = R"svg(
        <svg>
            <defs>
                <g transform="scale(2)">
                    <g transform="translate(10, 10)">
                        <circle r="5"/> <!-- Area pi*25 approx 78.5 -->
                    </g>
                </g>
            </defs>
        </svg>)svg";

    // Area: (pi * 25) * scale(2)^2 = pi * 100 approx 314.159
    EXPECT_NEAR(calculateTotalWorldArea(createWorldFromDefs(svg)), std::numbers::pi * 100.0, 1e-2);
}

TEST_F(SvgIntegrationTest, TransformerOrderAndExecution)
{
    // Подготовим данные для проверки
    std::vector<int> call_order;
    call_order.reserve(3u);

    const auto transformer1 = [&](SvgWorld &) {
        call_order.push_back(1);
    };
    const auto transformer2 = [&](SvgWorld &) {
        call_order.push_back(2);
    };
    const auto transformer3 = [&](SvgWorld &) {
        call_order.push_back(3);
    };

    std::stringstream ss("<svg/>");
    std::ignore = SvgWorldTransformers()
                    .addTransformer(transformer1)
                    .addTransformer(transformer2)
                    .addTransformer(transformer3)
                    .buildSurroundingPolygons(loadSvgWorld(ss));

    ASSERT_EQ(call_order.size(), 3u);

    EXPECT_EQ(call_order[0], 1);
    EXPECT_EQ(call_order[1], 2);
    EXPECT_EQ(call_order[2], 3);
}

TEST_F(SvgIntegrationTest, TransformerIdentity)
{
    const auto scaleTransformer = [](SvgWorld &w) {
        for (const auto &group : w.scene)
        {
            for (const auto &element : group.elements)
            {
                EXPECT_TRUE(!element.isEmpty());
                EXPECT_EQ(element.id(), "rect");
            }
        }
    };

    bool called = false;
    const auto transformer = [&](SvgWorld &w) {
        called = true;
        ASSERT_FALSE(w.scene.empty());
        w.scene[0].id_ += "_transformed";
    };

    std::stringstream ss("<svg><rect width='10' height='10'/></svg>");
    const auto final = SvgWorldTransformers()
                         .addTransformer(scaleTransformer)
                         .addTransformer(transformer)
                         .buildSurroundingPolygons(loadSvgWorld(ss));

    EXPECT_TRUE(called);
    EXPECT_EQ(final.scene.front().id(), "rect_transformed");
    EXPECT_TRUE(final.scene.front().elements.front().isFinal());
}

TEST_F(SvgIntegrationTest, UnionElementsTransformerMergesOverlappingShapes)
{
    /*
       Тест на слияние: Два перекрывающихся квадрата.
       Square 1: (0,0) to (20,20) -> Area = 400
       Square 2: (10,0) to (30,20) -> Area = 400
       Intersection area is (10 * 20) = 200.
       Total Union Area should be: 400 + 400 - 200 = 600.
       Если слияние НЕ работает, сумма площадей будет 800 (или около того).
    */
    const std::string svg = R"svg(
        <svg>
            <rect x="0" y="0" width="20" height="20"/>
            <rect x="10" y="0" width="20" height="20"/>
        </svg>)svg";

    std::stringstream ss(svg);
    const auto final_world = SvgWorldTransformers()
                               .addTransformer(&unionElementsTransformer)
                               .buildSurroundingPolygons(loadSvgWorld(ss));

    EXPECT_NEAR(calculateTotalWorldArea(final_world), 600.0, 1e-4);
}

TEST_F(SvgIntegrationTest, UnionElementsTransformerSimplifiesDisjointIslands)
{
    /*
       Тест на сохранение раздельных объектов:
       Два далеких друг от друга квадрата не должны слиться в один контур (по площади),
       но они должны быть обработаны как отдельные элементы.
    */
    const std::string svg = R"svg(
        <svg>
            <rect x="0" y="0" width="10" height="10"/>   <!-- Area 100 -->
            <rect x="100" y="100" width="10" height="10"/> <!-- Area 100 -->
        </svg>)svg";

    std::stringstream ss(svg);
    const auto final_world = SvgWorldTransformers()
                               .addTransformer(&unionElementsTransformer)
                               .addTransformer([](SvgWorld &w) {
                                   EXPECT_FALSE(hasHole(w));
                               })
                               .buildSurroundingPolygons(loadSvgWorld(ss));

    EXPECT_NEAR(calculateTotalWorldArea(final_world), 200.0, 1e-4);
}

TEST_F(SvgIntegrationTest, OuterBoundaryIntegrityWithInternalHoles)
{
    /*
       Тест: Проверка целостности внешней границы (Outer Hull).
       Мы создаем L-образную фигуру с дыркой внутри.
       L-shape координаты: (0,0), (10,0), (10,5), (5,5), (5,10), (0,10)
       Внутренняя дырка: круг или квадрат в центре.

        Математика:
        Площадь L-shape = 75.
        Выпуклая оболочка (Convex Hull) этого L-shape — это прямоугольник (0,0) to (10,10).
        Area Convex Hull = 100.

         Если тесселятор из-за дырки или мостиков исказит хотя бы одну крайнюю точку
         в сторону центра, площадь выпуклой оболочки станет < 100.
      */
    const std::string svg = R"svg(
       <svg>
        <path fill-rule="evenodd" d="M 0 0 L 10 0 L 10 5 L 5 5 L 5 10 L 0 10 Z M 2 2 L 4 2 L 3 5 Z" />
       </svg>)svg)svg";

    /*
     (0⋅0)−(0⋅10)=0(0⋅0)−(0⋅10)=0
     (10⋅5)−(0⋅10)=50(10⋅5)−(0⋅10)=50
     (10⋅10)−(5⋅5)=75(10⋅10)−(5⋅5)=75
     (5⋅10)−(10⋅0)=50(5⋅10)−(10⋅0)=50
     (0⋅0)−(10⋅0)=0(0⋅0)−(10⋅0)=0

  Сумма =0+50+75+50+0=175=0+50+75+50+0=175.
  Площадь =175/2=87.5=175/2=87.5.
     */
    const double expectedHullArea = 87.5;

    std::stringstream ss(svg);
    const auto final_world = SvgWorldTransformers()
                               .addTransformer(&unionElementsTransformer)
                               .addTransformer([](SvgWorld &w) {
                                   EXPECT_TRUE(hasHole(w)) << "Check test setup, hole is missing.";
                               })
                               .buildSurroundingPolygons(loadSvgWorld(ss));

    // 1. Собираем все точки из всех полученных элементов (Islands)
    std::vector<TestUtils::Point2D> all_points;
    for (const auto &group : final_world.scene)
    {
        for (const auto &element : group.elements)
        {
            // Используем ваш метод доступа к данным (get if Polyline)
            if (!element.isEmpty() && std::holds_alternative<Polyline>(element.data))
            {
                const auto &pl = std::get<Polyline>(element.data);
                for (const auto &v : pl)
                {
                    all_points.push_back({static_cast<double>(v.x()), static_cast<double>(v.y())});
                }
            }
        }
    }

    ASSERT_FALSE(all_points.empty()) << "No vertices found after transformation!";

    // 2. Считаем площадь выпуклой оболочки всех точек
    const double actualHullArea = TestUtils::calculateConvexHullArea(all_points);

    // Проверяем, что внешняя граница не была стянута внутрь (допустимая погрешность на float)
    EXPECT_NEAR(actualHullArea, expectedHullArea, 1e-4);
}

TEST_F(SvgIntegrationTest, OuterBoundaryIntegrityWithInternalTriangularHole)
{
    /*
       Тест: "Квадрат с треугольной дыркой".
       Внешний контур (Square): (0,0), (10,0), (10,10), (0,10). Area = 100.
       Внутренний контур (Triangle Hole): (2,2), (4,2), (3,5).

 Ожидаемый Convex Hull: Квадрат (0,0) to (10,10). Area = 100.
 Этот тест проверяет, что никакие "мостики" или операции Clipper/GLU
 не изменили положение внешних вершин и не создали новых крайних точек.
*/
    const std::string svg = R"svg(<svg>
            <path fill-rule="evenodd" d="M0,0 L10,0 L10,10 L0,10 Z M2,2 L4,2 L3,5 Z"/>
        </svg>)svg";

    const double expectedHullArea = 100.0;

    std::stringstream ss(svg);
    // Прогоняем через весь пайплайн до финальных полилиний
    const auto final_world = SvgWorldTransformers()
                               .addTransformer(&unionElementsTransformer)
                               .addTransformer([](SvgWorld &w) {
                                   EXPECT_TRUE(hasHole(w)) << "Check test setup, hole is missing.";
                               })
                               .buildSurroundingPolygons(loadSvgWorld(ss));

    // 1. Собираем все вершины из всех получившихся островов/элементов
    std::vector<TestUtils::Point2D> all_points;
    for (const auto &group : final_world.scene)
    {
        for (const auto &element : group.elements)
        {
            if (!element.isEmpty() && std::holds_alternative<Polyline>(element.data))
            {
                const auto &pl = std::get<Polyline>(element.data);
                for (const auto &v : pl)
                {
                    all_points.push_back({static_cast<double>(v.x()), static_cast<double>(v.y())});
                }
            }
            else if (!element.isEmpty() && std::holds_alternative<Loops>(element.data))
            {
                // Если по какой-то причине тесселятор вернул Loops (что маловероятно для
                // финализатора)
                const auto &loops = std::get<Loops>(element.data);
                for (const auto &pl : loops)
                {
                    for (const auto &v : pl)
                    {
                        all_points.push_back(
                          {static_cast<double>(v.x()), static_cast<double>(v.y())});
                    }
                }
            }
        }
    }

    ASSERT_FALSE(all_points.empty()) << "No vertices found!";

    // 2. Считаем площадь выпуклой оболочки (Convex Hull)
    const double actualHullArea = TestUtils::calculateConvexHullArea(all_points);

    /*
       Математическое ожидание: 100.0.
       Если результат будет < 100, значит мостик или дырка "прорезали" внешний контур.
       Если результат > 100, значит возникло паразитное расширение геометрии.
    */
    EXPECT_NEAR(actualHullArea, expectedHullArea, 1e-4);
}

// 14. Тест: Базовое отсечение маской (Intersection)
TEST_F(SvgIntegrationTest, ClipByDefBasicIntersection)
{
    /*
       Объект: Прямоугольник (0,0) -> (10,10). Area = 100.
       Маска в <defs>: Квадрат (2,2) -> (5,5). Area = 9.
       Ожидаемый результат: Маленький квадрат внутри (Area = 9).
    */
    const std::string svg = R"svg(
        <svg>
            <defs>
                <rect id="mask1" x="2" y="2" width="3" height="3"/>
            </defs>
            <rect x="0" y="0" width="10" height="10" clip-path="url(#mask1)"/>
        </svg>)svg";

    std::stringstream ss(svg);
    const auto final_world = SvgWorldTransformers()
                               .addTransformer(&clipByDefsTransformer)
                               .buildSurroundingPolygons(loadSvgWorld(ss));

    // Проверяем, что в мире остался объект с площадью 9
    ASSERT_FALSE(final_world.scene.empty());
    const double total_area = calculateTotalWorldArea(final_world);
    EXPECT_NEAR(total_area, 9.0, 1e-4);
}

// 15. Тест: Разрезание объекта на две части (Object Splitting)
TEST_F(SvgIntegrationTest, ClipByDefSplitsOneElementIntoTwo)
{
    const std::string svg = R"svg(
        <svg>
            <defs>
                <!-- Маска из двух разрозненных частей -->
                <g id="split_mask">
                   <rect x="0" y="0" width="4" height="10"/> <!-- Левая часть объекта -->
                   <rect x="6" y="0" width="4" height="10"/> <!-- Правая часть объекта -->
                </g>
            </defs>
            <!-- Объект: (0,0) -> (10, 10). Area = 100. Заливаем всё под mask "split_mask" -->
            <rect x="0" y="0" width="10" height="10" clip-path="url(#split_mask)"/>
        </svg>)svg";

    // При применении маски 'split_mask', прямоугольник (0,0)-(10,10) должен превратиться в два
    // независимых элемента: (0,0)-(4,10) и (6,0)-(10,10).
    std::stringstream ss(svg);
    const auto final_world = SvgWorldTransformers()
                               .addTransformer(&clipByDefsTransformer)
                               .buildSurroundingPolygons(loadSvgWorld(ss));

    // Проверяем: в сцене должно появиться больше элементов (или площадь должна соответствовать двум
    // кускам) Если наша реализация split-логики работает, то мы должны увидеть два разных
    // элемента/острова.
    const double total_area = calculateTotalWorldArea(final_world);
    EXPECT_NEAR(total_area, 80.0, 1e-4); // (4*10) + (4*10) = 80

    // Проверяем количество объектов: в нашей реализации split превращает один элемент в два разных
    // объекта в группе/сцене
    std::size_t total_elements = 0u;
    for (const auto &group : final_world.scene)
    {
        total_elements += group.elements.size();
    }
    EXPECT_GE(total_elements, 2u) << "Object should have been split into at least 2 elements.";
}

TEST_F(SvgIntegrationTest, ClipByDefPreservesTopologyWithHoles)
{
    const std::string svg = R"svg(
        <svg>
            <defs>
                <path id="donut_mask" clip-rule="evenodd" d="M 0 0 L 10 0 L 10 10 L 0 10 Z M 4 4 L 6 4 L 6 6 L 4 6 Z"/>
            </defs>
            <rect x="0" y="-2" width="15" height="15" clip-path="url(#donut_mask)"/>
        </svg>)svg";

    std::stringstream ss(svg);
    std::ignore = SvgWorldTransformers()
                    .addTransformer(&clipByDefsTransformer)
                    .addTransformer([](SvgWorld &w) {
                        EXPECT_TRUE(hasHole(w));
                        EXPECT_NEAR(calculateSignedGroupArea(w.scene), 96.0, 1e-4)
                          << "The clipped object should have the area of the donut (100 - 4).";
                    })
                    .buildSurroundingPolygons(loadSvgWorld(ss));
    // Note, we cannot test final polygon's area because it has a hole and tesselator does "wrong"
    // area as result (tests' math cannot account it properly easy). That's why we had to add
    // lambda-transformer before it.
}

TEST_F(SvgIntegrationTest, ClipByDefPreservesTopologyWithHolesNestedTagClipPath)
{
    // Note, naming <path> instead <clipPath> is against standard.
    const std::string svg = R"svg(
        <svg>
            <defs>
                <clipPath>
                  <path id="donut_mask" clip-rule="evenodd" fill-rule="inherit" d="M 0 0 L 10 0 L 10 10 L 0 10 Z M 4 4 L 6 4 L 6 6 L 4 6 Z"/>
                </clipPath>
            </defs>
            <rect x="0" y="-2" width="15" height="15" clip-path="url(#donut_mask)"/>
        </svg>)svg";

    std::stringstream ss(svg);
    std::ignore = SvgWorldTransformers()
                    .addTransformer(&clipByDefsTransformer)
                    .addTransformer([](SvgWorld &w) {
                        EXPECT_TRUE(hasHole(w));
                        EXPECT_NEAR(calculateSignedGroupArea(w.scene), 96.0, 1e-4)
                          << "The clipped object should have the area of the donut (100 - 4).";
                    })
                    .buildSurroundingPolygons(loadSvgWorld(ss));
}

TEST_F(SvgIntegrationTest, ClipByDefPreservesTopologyWithHolesNestedTagClipPathBothNamed)
{
    // Note, naming <path> is against standard, here we have both names set and check <clipPath> has
    // priority.
    const std::string svg = R"svg(
        <svg>
            <defs>
                <clipPath id="donut_mask">
                  <path id="invalid_name_given" clip-rule="evenodd" fill-rule="inherit" d="M 0 0 L 10 0 L 10 10 L 0 10 Z M 4 4 L 6 4 L 6 6 L 4 6 Z"/>
                </clipPath>
            </defs>
            <rect x="0" y="-2" width="15" height="15" clip-path="url(#donut_mask)"/>
        </svg>)svg";

    std::stringstream ss(svg);
    std::ignore = SvgWorldTransformers()
                    .addTransformer(&clipByDefsTransformer)
                    .addTransformer([](SvgWorld &w) {
                        EXPECT_TRUE(hasHole(w));
                        EXPECT_NEAR(calculateSignedGroupArea(w.scene), 96.0, 1e-4)
                          << "The clipped object should have the area of the donut (100 - 4).";
                    })
                    .buildSurroundingPolygons(loadSvgWorld(ss));
}

TEST_F(SvgIntegrationTest, ClipByDefPreservesTopologyWithHolesTagClipPath)
{
    const std::string svg = R"svg(
        <svg>
            <clipPath id="donut_mask">
                <path fill-rule="evenodd" d="M 0 0 L 10 0 L 10 10 L 0 10 Z M 4 4 L 6 4 L 6 6 L 4 6 Z"/>
            </clipPath>
            <rect x="0" y="-2" width="15" height="15" clip-path="url(#donut_mask)"/>
        </svg>)svg";

    std::stringstream ss(svg);
    std::ignore = SvgWorldTransformers()
                    .addTransformer(&clipByDefsTransformer)
                    .addTransformer([](SvgWorld &w) {
                        EXPECT_TRUE(hasHole(w));
                        EXPECT_NEAR(calculateSignedGroupArea(w.scene), 96.0, 1e-4)
                          << "The clipped object should have the area of the donut (100 - 4).";
                    })
                    .buildSurroundingPolygons(loadSvgWorld(ss));
}

TEST_F(SvgIntegrationTest, ClipInheritIsNotSupported)
{
    {
        const std::string svg = R"svg(
        <svg>
            <clipPath>
                <path id="donut_mask" clip-rule="inherit" d="M 0 0 L 10 0 L 10 10 L 0 10 Z M 4 4 L 6 4 L 6 6 L 4 6 Z"/>
            </clipPath>
            <rect x="0" y="-2" width="15" height="15" clip-path="url(#donut_mask)"/>
        </svg>)svg";

        std::stringstream ss(svg);
        auto w = loadSvgWorld(ss);
        EXPECT_THROW(clipByDefsTransformer(w), std::runtime_error);
    }
    {
        const std::string svg = R"svg(
        <svg>
            <clipPath>
                <path id="donut_mask" fill-rule="inherit" d="M 0 0 L 10 0 L 10 10 L 0 10 Z M 4 4 L 6 4 L 6 6 L 4 6 Z"/>
            </clipPath>
            <rect x="0" y="-2" width="15" height="15" clip-path="url(#donut_mask)"/>
        </svg>)svg";

        std::stringstream ss(svg);
        auto w = loadSvgWorld(ss);
        EXPECT_THROW(clipByDefsTransformer(w), std::runtime_error);
    }
}

TEST_F(SvgIntegrationTest, ClipByDefPreservesTopologyWithHolesShifted)
{
    /*
    Тело фигуры (X от 2 до 5)
      +---------+
      |         |
      |    +----+  <-- Вход в бывшую дырку (X=4)
      |    |
      |    +----+  <-- Граница клиппирования (X=5)
      |         |
      +---------+
    */
    const std::string svg = R"svg(
    <svg>
        <defs>
            <path id="donut_mask" fill-rule="evenodd" d="M 2 -2 L 12 0 L 12 8 L 2 6 Z M 4 2 L 6 2 L 6 4 L 4 4 Z"/>
        </defs>
        <rect x="0" y="0" width="5" height="10" clip-path="url(#donut_mask)"/>
    </svg>)svg";

    std::stringstream ss(svg);
    std::ignore = SvgWorldTransformers()
                    .addTransformer(&clipByDefsTransformer)
                    .addTransformer([](SvgWorld &w) {
                        EXPECT_FALSE(hasHole(w)) << "Hole had to become slice.";
                        EXPECT_NEAR(calculateSignedGroupArea(w.scene), 16.9, 1e-4)
                          << "The clipped object should have the area of the donut (100 - 4).";
                    })
                    .buildSurroundingPolygons(loadSvgWorld(ss));
}

TEST_F(SvgIntegrationTest, ClipWithBoundaryMaskNoPhantomParts)
{
    /*
       Объект: Квадрат (5,5) -> (10,10). Area = 25.
       Маска: Прямоугольник (-10,-10) -> (100,100). Полностью покрывает объект.
       Ожидание: Объект остается идентичным (Area 25), никаких "фантомных" выступов за границу
       объекта не должно быть.
    */
    const std::string svg = R"svg(
        <svg>
            <defs>
                <rect id="big_mask" x="-10" y="-10" width="200" height="200"/>
            </defs>
            <rect x="5" y="5" width="5" height="5" clip-path="url(#big_mask)"/>
        </svg>)svg";

    std::stringstream ss(svg);
    const auto final_world = SvgWorldTransformers()
                               .addTransformer(&clipByDefsTransformer)
                               .buildSurroundingPolygons(loadSvgWorld(ss));

    ASSERT_FALSE(final_world.scene.empty());
    EXPECT_NEAR(calculateTotalWorldArea(final_world), 25.0, 1e-4);
}

TEST_F(SvgIntegrationTest, ClipAndUnion)
{
    const std::string svg = R"svg(
        <svg xmlns:xlink="http://www.w3.org/1999/xlink" xmlns="http://www.w3.org/2000/svg"
            height="30" width="140" >
            <rect id="transp" ry="0" width="140" rx="0" y="0" height="30" x="0" fill="transparent" />
            <defs>
                <rect width="140" y="0" height="30" x="0" id="paddle_clip"/>
            </defs>
            <rect id="yellow" width="140" y="0" height="30" x="0" fill="#c0c0c0" />
            <g clip-path="url(#paddle_clip)" id="ribbons">
                <rect transform="rotate(-45, -99.704, 15.0)" width="420" y="-15.0" height="12.0" x="-309.704" fill="#EBC401" />
                <rect transform="rotate(-45, -65.7632, 15.0)" width="420" y="-15.0" height="12.0" x="-275.7632" fill="#D8B102" />
                <rect transform="rotate(-45, -31.8224, 15.0)" width="420" y="-15.0" height="12.0" x="-241.8224" fill="#C59E04" />
                <rect transform="rotate(-45, 2.1184, 15.0)" width="420" y="-15.0" height="12.0" x="-207.8816" fill="#B18B05" />
                <rect transform="rotate(-45, 36.0592, 15.0)" width="420" y="-15.0" height="12.0" x="-173.9408" fill="#9E7806" />
                <rect transform="rotate(-45, 70.0, 15.0)" width="420" y="-15.0" height="12.0" x="-140.0" fill="#8B6508" />
                <rect transform="rotate(-45, 103.9408, 15.0)" width="420" y="-15.0" height="12.0" x="-106.0592" fill="#9E7806" />
                <rect transform="rotate(-45, 137.8816, 15.0)" width="420" y="-15.0" height="12.0" x="-72.1184" fill="#B18B05" />
                <rect transform="rotate(-45, 171.8224, 15.0)" width="420" y="-15.0" height="12.0" x="-38.1776" fill="#C59E04" />
                <rect transform="rotate(-45, 205.7632, 15.0)" width="420" y="-15.0" height="12.0" x="-4.2368" fill="#D8B102" />
                <rect transform="rotate(-45, 239.704, 15.0)" width="420" y="-15.0" height="12.0" x="29.704" fill="#EBC401" />
                <rect transform="rotate(-45, 273.6448, 15.0)" width="420" y="-15.0" height="12.0" x="63.6448" fill="#FFD700" />
                <rect transform="rotate(-45, 307.5856, 15.0)" width="420" y="-15.0" height="12.0" x="97.5856" fill="#EBC401" />
                <rect transform="rotate(-45, 341.5264, 15.0)" width="420" y="-15.0" height="12.0" x="131.5264" fill="#D8B102" />
                <rect transform="rotate(-45, 375.4672, 15.0)" width="420" y="-15.0" height="12.0" x="165.4672" fill="#C59E04" />
                <rect transform="rotate(-45, 409.408, 15.0)" width="420" y="-15.0" height="12.0" x="199.408" fill="#B18B05" />
                <rect transform="rotate(-45, 443.3488, 15.0)" width="420" y="-15.0" height="12.0" x="233.3488" fill="#9E7806" />
                <rect transform="rotate(-45, 477.2896, 15.0)" width="420" y="-15.0" height="12.0" x="267.2896" fill="#8B6508" />
                <rect transform="rotate(-45, 511.2304, 15.0)" width="420" y="-15.0" height="12.0" x="301.2304" fill="#9E7706" />
                <rect transform="rotate(-45, 545.1712, 15.0)" width="420" y="-15.0" height="12.0" x="335.1712" fill="#B18B05" />
                <rect transform="rotate(-45, 579.112, 15.0)" width="420" y="-15.0" height="12.0" x="369.112" fill="#C59E04" />
            </g>
        </svg>
       )svg";

    const auto validatePolyline = [](const Polyline &poly, const std::string &stage) {
        for (const auto &vertex : poly)
        {
            // Проверяем, что ни одна вершина не вылетела за границы маски [0, 140]
            // x [0, 30]
            EXPECT_GE(vertex.x(), -1e-5) << "Vertex X below mask boundary at " << stage;
            EXPECT_LE(vertex.x(), 140.0 + 1e-5) << "Vertex X above mask boundary at " << stage;
            EXPECT_GE(vertex.y(), -1e-5) << "Vertex Y below mask boundary at " << stage;
            EXPECT_LE(vertex.y(), 30.0 + 1e-5) << "Vertex Y above mask boundary at " << stage;
        }
    };

    const auto validateCoordinates = [&validatePolyline](const SvgWorld &world,
                                                         const std::string &stage) {
        for (const auto &group : world.scene)
        {
            for (const auto &element : group.elements)
            {
                if (auto *loops_ptr = std::get_if<Loops>(&element.data))
                {
                    for (const Polyline &poly : *loops_ptr)
                    {
                        validatePolyline(poly, stage);
                    }
                }
                else if (auto *poly_ptr = std::get_if<Polyline>(&element.data))
                {
                    validatePolyline(*poly_ptr, stage);
                }
            }
        }
    };

    std::stringstream ss(svg);
    const auto final_world =
      SvgWorldTransformers()
        .addTransformer([](SvgWorld &w) {
            EXPECT_EQ(w.scene.size(), 3u)
              << "NoProcessors yet. We should have 2 rect + 1 g at top level.";
        })
        .addTransformer(&clipByDefsTransformer) // Сначала CLIP
        .addTransformer([&validateCoordinates](SvgWorld &w) {
            validateCoordinates(w, "clippedWorld");
            EXPECT_EQ(w.scene.size(), 3u) << "Clipped. We should have 2 rect + 1 g at top level.";
        })
        .addTransformer(&unionElementsTransformer) // Затем UNION
        .addTransformer([&validateCoordinates](SvgWorld &w) {
            validateCoordinates(w, "unionedWorld");
            EXPECT_EQ(w.scene.size(), 1u) << "Union. Only 1 element remains.";
        })
        .buildSurroundingPolygons(loadSvgWorld(ss));

    ASSERT_FALSE(final_world.scene.empty()) << "Scene should not be empty";
    validateCoordinates(final_world, "finalWorld");
}

TEST_F(SvgIntegrationTest, ViewBoxClippingAtLoadTime)
{
    /*
       Сценарий 1: Частичное пересечение (Partial Overlap)
       ViewBox: [x=10, y=10, w=50, h=50]
       Объект: rect x=0, y=0, w=30, h=30 (перекрывает corner 10,10 -> 30,30)
       Ожидаемая площадь после клиппинга: (30-10)*(30-10) = 400.
    */
    const std::string svg_partial = R"svg(
        <svg viewBox="10 10 50 50">
            <rect x="0" y="0" width="30" height="30"/>
        </svg>)svg";

    std::stringstream ss(svg_partial);
    const auto final_world =
      loadSvgWorld(ss); // Здесь происходит вызов clipLoopToViewBox внутри parseSvgWorld

    // Проверяем, что объект был обрезан до 400 единиц площади
    EXPECT_NEAR(calculateTotalWorldArea(final_world), 400.0, 1e-4)
      << "Object should be clipped to the viewBox boundaries [10, 30]";

    /*
       Сценарий 2: Полное исключение (Full Exclusion)
       ViewBox: [x=50, y=50, w=10, h=10]
       Объект: rect x=0, y=0, w=10, h=10
       Ожидаемый результат: Пустая сцена (все вершины отсечены).
    */
    const std::string svg_excluded = R"svg(
        <svg viewBox="50 50 10 10">
            <rect x="0" y="0" width="10" height="10"/>
        </svg>)svg";

    std::stringstream ss2(svg_excluded);
    const auto final_world_empty = loadSvgWorld(ss2);
    EXPECT_NEAR(calculateTotalWorldArea(final_world_empty), 0.0, 1e-4)
      << "Object entirely outside viewBox should result in zero area.";

    /*
       Сценарий 3: Отрицательные координаты (Negative Offset)
       ViewBox: [x=-50, y=-50, w=100, h=100]
       Объект: rect x=-60, y=-60, w=70, h=70
       Видимая часть объекта: от (-50,-50) до (10,10). Размер 60x60.
       Ожидаемая площадь: 3600.
    */
    const std::string svg_negative = R"svg(
        <svg viewBox="-50 -50 100 100">
            <rect x="-60" y="-60" width="70" height="70"/>
        </svg>)svg";

    std::stringstream ss3(svg_negative);
    const auto final_world_neg = loadSvgWorld(ss3);
    EXPECT_NEAR(calculateTotalWorldArea(final_world_neg), 3600.0, 1e-4)
      << "Clipping should work correctly with negative viewBox offsets.";
}

TEST_F(SvgIntegrationTest, ViewBoxZeroOrTinySize)
{
    // Проверка на устойчивость к экстремальным (нулевым/очень маленьким) размерам
    const std::string svg_zero =
      R"svg(<svg viewBox="0 0 0 0"><rect x="-10" y="-10" width="50" height="50"/></svg>)svg";

    std::stringstream ss(svg_zero);
    const auto final_world = loadSvgWorld(ss);
    EXPECT_NEAR(calculateTotalWorldArea(final_world), 0.0, 1e-7)
      << "Zero-size viewBox should clip everything to nothing.";
}

TEST_F(SvgIntegrationTest, NoClippingViewBox)
{
    static constexpr bool kDisableClip = false;
    const std::string svg_zero =
      R"svg(<svg viewBox="0 0 0 0"><rect x="-10" y="-10" width="50" height="50"/></svg>)svg";

    std::stringstream ss(svg_zero);
    const auto final_world = loadSvgWorld(ss, kDisableClip);
    EXPECT_NEAR(calculateTotalWorldArea(final_world), 2500, 1e-4) << "Clip was disabled.";
}

//==============================================================================
// Repro tests for issue/tess_svg_clip_transform_bug.md (clip-path vs transforms).
//
// CONTRACT (confirmed with the game-chain owner): tess_svg output must contain the
// EXTERNAL SHAPE ONLY. Noise spots exist to simulate grain inside a plate; they are
// clipped so they can never leave the shape, and `unionElementsTransformer` then
// merges everything into the exterior contour - interior noise is ABSORBED and must
// NOT appear in the final JSON. The same holds for transformed scenes: the whole
// scene translates together and the final JSON is still just the (translated) shape.
//
// Scenes A-E of the bug report, re-checked against that contract:
//   A: addNoise scene, no transform      -> OK: clip keeps the 158 circles intersecting
//      the clip diamond, union absorbs them, final JSON = plate only. (The report's
//      "children are silently dropped" was a MISDIAGNOSIS: it inspected the final JSON
//      where absorption hides correctly-clipped noise. See after-clip assertions.)
//   B: addNoise scene + translate(60,40) -> BROKEN: children ARE parsed translated, but
//      the clip mask stays in raw <defs> coordinates, so translated circles are cut by
//      the UNTRANSFORMED diamond; fragments outside the translated plate survive and
//      leak into the final JSON as separate noise polygons (34 extra entities).
//   C: minimal <rect clip-path> inside a transformed <g> -> BROKEN: per SVG 1.1
//      ("clipPathUnits=userSpaceOnUse": clip contents live in the user space of the
//      element REFERENCING the clipPath, ancestor transforms included) the clip rect
//      must map to world [110..150]x[90..130]; tess_svg intersects against the raw
//      clip rect and yields [70..90]x[50..90].
//   D: control - transform WITHOUT clip (must pass before and after any fix).
//   E: minimal untransformed <g clip-path> -> OK at both stages: blue circle (inside
//      the clip region) survives clipping, green (outside) is cut off; final JSON =
//      red rect only (union absorption). The report's "both circles dropped" claim
//      refers to the final JSON and is expected shape-only behavior, not a bug.
//
// Status on the buggy code: A, D and E PASS (they pin the correct contract); C and B
// FAIL by design - they are the acceptance criteria for the clip-transform fix.
//
// Sharp clip-mechanism assertions target the world snapshot taken right after
// `clipByDefsTransformer` (the `afterClip` stage), because union absorption makes the
// final world blind to "clipped correctly" vs "dropped" for interior noise.
//
// Run: ./build/Desktop-Debug/tess_svg_tests --gtest_filter='*ClipTransformBug*'
//==============================================================================

namespace {

using Pt = std::pair<double, double>;

/// @brief Tolerance for exact geometry comparisons (float pipeline + Clipper rounding).
constexpr double kGeomTol = 1e-2;

/// @brief Tolerance for "vertex stays inside the clip region" checks (matches the bug report).
constexpr double kClipTol = 0.5;

/// @brief Resolves a path inside <repo>/test_data/ regardless of the current working directory.
std::filesystem::path clipBugTestData(const std::string &fileName)
{
    // __FILE__ is <repo>/tests/svg_integration_tests.cpp as passed to the compiler (absolute).
    return std::filesystem::path(__FILE__).parent_path().parent_path() / "test_data" / fileName;
}

std::string readWholeFile(const std::filesystem::path &path)
{
    std::ifstream stream(path, std::ios::in);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>{}};
}

/// @brief All scene vertices (Loops or already-finalized Polyline), in world coordinates.
std::vector<Pt> collectVerts(const SvgWorld &world)
{
    std::vector<Pt> pts;
    for (const auto &group : world.scene)
    {
        for (const auto &element : group.elements)
        {
            if (const auto *loops = std::get_if<Loops>(&element.data))
            {
                for (const auto &polyline : *loops)
                {
                    for (const auto &v : polyline)
                    {
                        pts.emplace_back(static_cast<double>(v.x()), static_cast<double>(v.y()));
                    }
                }
            }
            else if (const auto *polyline = std::get_if<Polyline>(&element.data))
            {
                for (const auto &v : *polyline)
                {
                    pts.emplace_back(static_cast<double>(v.x()), static_cast<double>(v.y()));
                }
            }
        }
    }
    return pts;
}

std::vector<Pt> collectGroupVerts(const SvgGroup &group)
{
    const SvgWorld single{.scene = {group}, .defs = {}};
    return collectVerts(single);
}

struct VertBBox
{
    double minX = 0.0;
    double minY = 0.0;
    double maxX = 0.0;
    double maxY = 0.0;
};

std::optional<VertBBox> bboxOf(const std::vector<Pt> &pts)
{
    if (pts.empty())
    {
        return std::nullopt;
    }
    VertBBox box;
    box.minX = box.maxX = pts.front().first;
    box.minY = box.maxY = pts.front().second;
    for (const auto &[x, y] : pts)
    {
        box.minX = std::min(box.minX, x);
        box.maxX = std::max(box.maxX, x);
        box.minY = std::min(box.minY, y);
        box.maxY = std::max(box.maxY, y);
    }
    return box;
}

std::string bboxString(const std::optional<VertBBox> &box)
{
    if (!box.has_value())
    {
        return "<empty>";
    }
    return std::format("x[{:.3f}..{:.3f}] y[{:.3f}..{:.3f}]", box->minX, box->maxX, box->minY,
                       box->maxY);
}

/// @brief Number of vertices OUTSIDE the L1 (taxi) ball around (cx, cy) with radius `radius`.
std::size_t countOutsideL1(const std::vector<Pt> &pts, double cx, double cy, double radius,
                           double tol)
{
    return std::count_if(pts.begin(), pts.end(), [&](const Pt &p) {
        return std::abs(p.first - cx) + std::abs(p.second - cy) > radius + tol;
    });
}

/// @brief Distance from (cx, cy) to the closest vertex. Used to prove presence/absence of a
/// specific circle: its tessellated vertices sit exactly at distance r from the center, so a
/// surviving circle yields ~r here while a dropped one leaves only far-away foreign geometry.
double minVertexDistance(const std::vector<Pt> &pts, double cx, double cy)
{
    double best = std::numeric_limits<double>::max();
    for (const auto &[x, y] : pts)
    {
        best = std::min(best, std::hypot(x - cx, y - cy));
    }
    return best;
}

std::string describeElement(const ParsedSvgElement &element)
{
    const char *dataType =
      std::holds_alternative<Loops>(element.data)
        ? "Loops"
        : (std::holds_alternative<Polyline>(element.data) ? "Polyline" : "empty");
    std::vector<Pt> one;
    const SvgWorld single{.scene = {SvgGroup{"", {element}, {}}}, .defs = {}};
    one = collectVerts(single);
    return std::format("element id='{}' data={} vertices={} bbox={}", element.id(), dataType,
                       one.size(), bboxString(bboxOf(one)));
}

/// @brief Compact human-readable dump of defs + scene structure, for failure messages and gdb
/// sessions.
std::string describeWorld(const SvgWorld &world)
{
    std::ostringstream os;
    os << "--- world dump ---\n";
    os << "defs: " << world.defs.size() << " group(s)\n";
    for (const auto &group : world.defs)
    {
        os << "  defs g id='" << group.id() << "' elements=" << group.elements.size()
           << " bbox=" << bboxString(bboxOf(collectGroupVerts(group))) << "\n";
    }
    os << "scene: " << world.scene.size() << " group(s)\n";
    for (std::size_t i = 0; i < world.scene.size(); ++i)
    {
        const auto &group = world.scene[i];
        const auto clipIt = group.attributes.find("clip-path");
        const auto transIt = group.attributes.find("transform");
        os << "  scene[" << i << "] g id='" << group.id() << "'"
           << (clipIt != group.attributes.end() ? " clip-path=" + clipIt->second : "")
           << (transIt != group.attributes.end() ? " transform=" + transIt->second : "")
           << " elements=" << group.elements.size()
           << " bbox=" << bboxString(bboxOf(collectGroupVerts(group))) << "\n";
        const std::size_t detailed = std::min<std::size_t>(group.elements.size(), 6u);
        for (std::size_t k = 0; k < detailed; ++k)
        {
            os << "    " << describeElement(group.elements[k]) << "\n";
        }
        if (group.elements.size() > detailed)
        {
            os << "    ... " << (group.elements.size() - detailed) << " more element(s)\n";
        }
    }
    return os.str();
}

/// @brief Runs the engine pipeline (clip -> union -> finalize) and snapshots the world right
/// after clipByDefsTransformer, where per-element clipping results are still observable.
struct ClipBugPipelineResult
{
    SvgWorld afterClip;  ///< Snapshot taken immediately after clipByDefsTransformer.
    SvgWorld finalWorld; ///< Fully processed world (clip -> union -> finalize).
};

ClipBugPipelineResult runClipToFinalPipeline(const std::string &svgContent)
{
    std::stringstream ss(svgContent);
    SvgWorld snapshot;
    SvgWorld finalWorld = SvgWorldTransformers()
                            .addTransformer(&clipByDefsTransformer)
                            .addTransformer([&snapshot](SvgWorld &w) {
                                snapshot = w;
                            })
                            .addTransformer(&unionElementsTransformer)
                            .buildSurroundingPolygons(loadSvgWorld(ss));
    return ClipBugPipelineResult{std::move(snapshot), std::move(finalWorld)};
}

/// @brief Scoped override of the global ellipse rasterization density.
struct EllipsePointsGuard
{
    const std::size_t saved;
    explicit EllipsePointsGuard(std::size_t points) :
        saved(ELLIPSE_POINTS)
    {
        ELLIPSE_POINTS = points;
    }
    ~EllipsePointsGuard()
    {
        ELLIPSE_POINTS = saved;
    }
};

} // namespace

// --- Scene D (control): transform without clip. Passes before AND after the fix. -------

TEST_F(SvgIntegrationTest, ClipTransformBugDTransformWithoutClipControl)
{
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="300" height="260">
  <g transform="translate(60, 40)">
    <rect x="10" y="10" width="80" height="80" fill="#ff0000" />
  </g>
</svg>)svg";

    const auto pipeline = runClipToFinalPipeline(svg);
    const auto pts = collectVerts(pipeline.finalWorld);
    const auto box = bboxOf(pts);

    {
        SCOPED_TRACE("Scene D control: transformed rect must land at x[70..150] y[50..130].");
        SCOPED_TRACE(describeWorld(pipeline.finalWorld));
        ASSERT_TRUE(box.has_value()) << "No geometry produced at all.";
        EXPECT_NEAR(box->minX, 70.0, kGeomTol);
        EXPECT_NEAR(box->maxX, 150.0, kGeomTol);
        EXPECT_NEAR(box->minY, 50.0, kGeomTol);
        EXPECT_NEAR(box->maxY, 130.0, kGeomTol);
    }
    EXPECT_NEAR(calculateTotalWorldArea(pipeline.finalWorld), 6400.0, 1e-2);
}

// --- Scene C: minimal transformed element with clip-path. ------------------------------

TEST_F(SvgIntegrationTest, ClipTransformBugCMinimalTransformedClip)
{
    /*
       Per SVG 1.1 (clipPathUnits="userSpaceOnUse") the clipPath contents are expressed in the
       user space of the element REFERENCING the clipPath - ancestor transforms included:
         clip rect (50,50,40,40) -> world [110..150] x [90..130]  (after translate(60,40))
         rect geometry           -> world [70..150] x [50..130]   (after translate(60,40))
         expected intersection   -> [110..150] x [90..130], area 1600.
       Buggy behavior intersects against the RAW clip rect [50..90] x [50..90] and yields
       [70..90] x [50..90].
    */
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="300" height="260">
  <defs>
    <clipPath clipPathUnits="userSpaceOnUse" id="clipID">
      <rect x="50" y="50" width="40" height="40" />
    </clipPath>
  </defs>
  <g transform="translate(60, 40)" id="transformID">
    <rect id="rectID" x="10" y="10" width="80" height="80" fill="#ff0000" clip-path="url(#clipID)" />
  </g>
</svg>)svg";

    const auto pipeline = runClipToFinalPipeline(svg);

    {
        SCOPED_TRACE("Scene C after-clip stage: one group, one clipped element.");
        SCOPED_TRACE(describeWorld(pipeline.afterClip));
        ASSERT_EQ(pipeline.afterClip.scene.size(), 1u);
        ASSERT_EQ(pipeline.afterClip.scene[0].elements.size(), 1u);

        const auto box = bboxOf(collectVerts(pipeline.afterClip));
        ASSERT_TRUE(box.has_value());
        EXPECT_NEAR(box->minX, 110.0, kGeomTol)
          << "Clip geometry must be transformed by the referencing element's user space.";
        EXPECT_NEAR(box->maxX, 150.0, kGeomTol);
        EXPECT_NEAR(box->minY, 90.0, kGeomTol);
        EXPECT_NEAR(box->maxY, 130.0, kGeomTol);
    }
    {
        SCOPED_TRACE("Scene C final stage: intersection square x[110..150] y[90..130], area 1600.");
        SCOPED_TRACE(describeWorld(pipeline.finalWorld));
        const auto box = bboxOf(collectVerts(pipeline.finalWorld));
        ASSERT_TRUE(box.has_value());
        EXPECT_NEAR(box->minX, 110.0, kGeomTol);
        EXPECT_NEAR(box->maxX, 150.0, kGeomTol);
        EXPECT_NEAR(box->minY, 90.0, kGeomTol);
        EXPECT_NEAR(box->maxY, 130.0, kGeomTol);
        EXPECT_NEAR(calculateTotalWorldArea(pipeline.finalWorld), 1600.0, 1e-2);
    }
}

// --- Scene E: minimal untransformed clipped group. -------------------------------------

TEST_F(SvgIntegrationTest, ClipTransformBugEMinimalUntransformedGroupClip)
{
    /*
       <g clip-path="url(#c)"> holds:
         - blue circle (70,70) r=5, fully INSIDE the clip rect [50..90]x[50..90] -> must survive;
         - green circle (20,20) r=5, fully OUTSIDE -> must be dropped.
       Buggy behavior drops BOTH children (the whole clipped group vanishes).

       The final world cannot observe the difference here: union would absorb the blue circle
       into the overlapping red rect anyway - hence the after-clip stage assertions.
    */
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
  <defs>
    <clipPath clipPathUnits="userSpaceOnUse" id="c">
      <rect x="50" y="50" width="40" height="40" />
    </clipPath>
  </defs>
  <rect x="10" y="10" width="80" height="80" fill="#ff0000" />
  <g clip-path="url(#c)">
    <circle cx="70" cy="70" r="5" fill="#0000ff" />
    <circle cx="20" cy="20" r="5" fill="#00ff00" />
  </g>
</svg>)svg";

    const auto pipeline = runClipToFinalPipeline(svg);

    {
        SCOPED_TRACE("Scene E after-clip stage: red rect group + clipped group with blue only.");
        SCOPED_TRACE(describeWorld(pipeline.afterClip));
        // scene[0]: unclipped red rect; scene[1]: the clipped <g> (must not vanish).
        ASSERT_EQ(pipeline.afterClip.scene.size(), 2u)
          << "The clipped group must survive clipping (currently dropped entirely).";

        const auto redBox = bboxOf(collectGroupVerts(pipeline.afterClip.scene[0]));
        ASSERT_TRUE(redBox.has_value());
        EXPECT_NEAR(redBox->minX, 10.0, kGeomTol);
        EXPECT_NEAR(redBox->maxX, 90.0, kGeomTol);
        EXPECT_NEAR(redBox->minY, 10.0, kGeomTol);
        EXPECT_NEAR(redBox->maxY, 90.0, kGeomTol);

        ASSERT_EQ(pipeline.afterClip.scene[1].elements.size(), 1u)
          << "Exactly one child (the blue circle inside the clip region) must survive; "
          << "the green circle lies outside the clip rect.";

        const auto blueBox = bboxOf(collectGroupVerts(pipeline.afterClip.scene[1]));
        ASSERT_TRUE(blueBox.has_value());
        EXPECT_NEAR(blueBox->minX, 65.0, kGeomTol) << "Blue circle bbox must be ~x[65..75].";
        EXPECT_NEAR(blueBox->maxX, 75.0, kGeomTol);
        EXPECT_NEAR(blueBox->minY, 65.0, kGeomTol) << "Blue circle bbox must be ~y[65..75].";
        EXPECT_NEAR(blueBox->maxY, 75.0, kGeomTol);
    }
    {
        SCOPED_TRACE("Scene E final stage (shape-only contract): the blue circle lies inside the "
                     "red rect, so union absorbs it - final JSON is the red rect ONLY.");
        SCOPED_TRACE(describeWorld(pipeline.finalWorld));
        ASSERT_EQ(pipeline.finalWorld.scene.size(), 1u);
        ASSERT_EQ(pipeline.finalWorld.scene[0].elements.size(), 1u);
        const auto box = bboxOf(collectVerts(pipeline.finalWorld));
        ASSERT_TRUE(box.has_value());
        EXPECT_NEAR(box->minX, 10.0, kGeomTol);
        EXPECT_NEAR(box->maxX, 90.0, kGeomTol);
        EXPECT_NEAR(box->minY, 10.0, kGeomTol);
        EXPECT_NEAR(box->maxY, 90.0, kGeomTol);
        EXPECT_NEAR(calculateTotalWorldArea(pipeline.finalWorld), 6400.0, 1e-2);
    }
}

// --- Scene A: full addNoise scene, no transform (fixture from the bug report). ---------

TEST_F(SvgIntegrationTest, ClipTransformBugAAddNoiseUntransformed)
{
    /*
       Fixture: test_data/clip_bug_a_addnoise_untransformed.svg - the exact scene A of the bug
       report: 300 circles inside <g clip-path="url(#auto-unique-1001)">, clipPath clones the
       plate diamond (center (100,100), L1 radius 90). Precomputed from the fixture:
         - 158 circles intersect the clip diamond -> must survive clipping (23 of them trimmed).
           Support criterion: a circle intersects the closed L1 ball iff max(0, d - 90) <=
       r*sqrt(2), where d = L1 distance of the center (steepest L1 descent is diagonal); nearest
       margins are +/-0.02, so the count is exact AT FULL RESOLUTION;
          - scene-relative LOD changes that picture: r~1.78 circles in a 200x200 scene degrade
            to 10-gons whose inscribed sagitta (~0.087) exceeds the +/-0.02 margins, so one
            margin-grazing polygon falls entirely outside by construction (157 survive at the
            current band). The count assertion below is therefore a floor, not an equality; the
            sharp resolution-independent proof is the fully-inside circle presence check;
         - 142 circles lie fully inside, the rest are cut off entirely;
         - the circle at (144.6130, 95.1479) r=1.78 lies fully inside and is >= 9 units away from
           any other circle -> presence is unambiguous via vertex distance.
       This scene PASSES on the buggy code too: the report's "all 300 circles dropped" claim was
       about the FINAL JSON, where union absorption of interior noise is the intended shape-only
       behavior. The after-clip assertions below prove the clip machinery keeps the children.
    */
    const EllipsePointsGuard ellipseGuard{128}; // engine pipeline runs with --epoints 128

    const std::filesystem::path svgPath = clipBugTestData("clip_bug_a_addnoise_untransformed.svg");
    ASSERT_TRUE(std::filesystem::exists(svgPath)) << "Missing test fixture: " << svgPath;
    const auto pipeline = runClipToFinalPipeline(readWholeFile(svgPath));

    {
        SCOPED_TRACE("Scene A after-clip stage: plate group + clipped group with the surviving "
                     "noise circles.");
        SCOPED_TRACE(describeWorld(pipeline.afterClip));
        ASSERT_EQ(pipeline.afterClip.scene.size(), 2u);
        ASSERT_EQ(pipeline.afterClip.scene[0].elements.size(), 1u) << "Plate must survive.";
        // Full-resolution precompute: 158. LOD-degraded polygons may legitimately drop a few
        // margin-grazers (see fixture note); the floor proves the clip machinery keeps the
        // children instead of dropping them wholesale.
        EXPECT_GE(pipeline.afterClip.scene[1].elements.size(), 150u)
          << "The vast majority of clip-intersecting circles must survive clipping (children of "
          << "a clipped group are NOT dropped by the clip machinery).";
    }
    {
        SCOPED_TRACE("Scene A containment: no vertex may leave the clip diamond.");
        const auto pts = collectVerts(pipeline.afterClip);
        ASSERT_FALSE(pts.empty());
        EXPECT_EQ(countOutsideL1(pts, 100.0, 100.0, 90.0, kClipTol), 0u)
          << "Clipped geometry must stay inside the clip region (diamond centered at (100,100)).";
    }
    {
        SCOPED_TRACE("Scene A presence: fully-inside circle must not be dropped.");
        const auto pts = collectVerts(pipeline.afterClip);
        EXPECT_NEAR(minVertexDistance(pts, 144.6130, 95.1479), 1.78, 0.05)
          << "Circle at (144.6130, 95.1479) r=1.78 lies fully inside the clip region; its "
          << "vertices must remain at distance ~r from the center.";
    }
    {
        SCOPED_TRACE("Scene A final stage (shape-only contract): interior noise is absorbed by "
                     "union, final JSON must contain the plate ONLY.");
        SCOPED_TRACE(describeWorld(pipeline.finalWorld));
        ASSERT_EQ(pipeline.finalWorld.scene.size(), 1u)
          << "Interior noise must be merged into the exterior contour, not emitted as entities.";
        ASSERT_EQ(pipeline.finalWorld.scene[0].elements.size(), 1u);
        const auto box = bboxOf(collectVerts(pipeline.finalWorld));
        ASSERT_TRUE(box.has_value());
        EXPECT_NEAR(box->minX, 10.0, kGeomTol);
        EXPECT_NEAR(box->maxX, 190.0, kGeomTol);
        EXPECT_NEAR(box->minY, 10.0, kGeomTol);
        EXPECT_NEAR(box->maxY, 190.0, kGeomTol);
        // Diamond with both diagonals = 180 -> area = 180 * 180 / 2 = 16200.
        EXPECT_NEAR(calculateTotalWorldArea(pipeline.finalWorld), 16200.0, 1e-2);
    }
}

// --- Scene B: full addNoise scene with translate(60, 40) (fixture from the bug report). -

TEST_F(SvgIntegrationTest, ClipTransformBugBAddNoiseTransformed)
{
    /*
       Fixture: test_data/clip_bug_b_addnoise_transformed.svg - scene A wrapped into
       <g transform="translate(60, 40)">. Per spec everything translates together:
         - plate diamond corners -> (160,50), (250,140), (160,230), (70,140);
         - clip region           -> translated diamond, center (160,140), L1 radius 90;
         - circle at local (144.6130, 95.1479) r=1.78 must appear at the TRANSLATED center
           (204.6130, 135.1479);
         - ZERO vertices outside the translated diamond; final JSON = translated plate ONLY.

       ACTUAL mechanism on the buggy code (more precise than the report's "children lose the
       transform"): children ARE parsed with the ancestor translate baked in, but the clip mask
       stays in raw <defs> coordinates, so translated circles are intersected with the
       UNTRANSFORMED diamond. Circles whose translated position falls outside the raw diamond
       are cut away entirely (e.g. the one at (204.6130, 135.1479) below is missing); circles
       near the lens of the two diamonds are trimmed and their fragments leak OUTSIDE the
       translated plate, becoming separate noise polygons in the final JSON (~5195 of 5281
       vertices outside the translated diamond, 34 extra entities). The check at
       (77.9130, 138.4000) passes even on the buggy code: that circle's translated position lies
       inside the raw diamond too, so it survives whole - proof that the parsing stage transforms
       children correctly and the fault is isolated to the clip stage.
    */
    const EllipsePointsGuard ellipseGuard{128}; // engine pipeline runs with --epoints 128

    const std::filesystem::path svgPath = clipBugTestData("clip_bug_b_addnoise_transformed.svg");
    ASSERT_TRUE(std::filesystem::exists(svgPath)) << "Missing test fixture: " << svgPath;
    const auto pipeline = runClipToFinalPipeline(readWholeFile(svgPath));

    {
        SCOPED_TRACE("Scene B after-clip stage: translated plate corners must be present.");
        SCOPED_TRACE(describeWorld(pipeline.afterClip));
        ASSERT_EQ(pipeline.afterClip.scene.size(), 2u);
        const auto plateBox = bboxOf(collectGroupVerts(pipeline.afterClip.scene[0]));
        ASSERT_TRUE(plateBox.has_value());
        EXPECT_NEAR(plateBox->minX, 70.0, kGeomTol) << "Translated plate spans x[70..250].";
        EXPECT_NEAR(plateBox->maxX, 250.0, kGeomTol);
        EXPECT_NEAR(plateBox->minY, 50.0, kGeomTol) << "Translated plate spans y[50..230].";
        EXPECT_NEAR(plateBox->maxY, 230.0, kGeomTol);

        const auto platePts = collectGroupVerts(pipeline.afterClip.scene[0]);
        for (const auto &[cx, cy] :
             {std::pair{160.0, 50.0}, {250.0, 140.0}, {160.0, 230.0}, {70.0, 140.0}})
        {
            EXPECT_LT(minVertexDistance(platePts, cx, cy), 0.5)
              << "Translated plate corner (" << cx << ", " << cy << ") is missing.";
        }
    }
    {
        SCOPED_TRACE("Scene B after-clip stage (mechanism documentation): a circle whose "
                     "translated position lies inside the RAW diamond too survives whole at its "
                     "correct translated position even with the bug - children ARE transformed at "
                     "parse time.");
        const auto pts = collectVerts(pipeline.afterClip);
        EXPECT_NEAR(minVertexDistance(pts, 77.9130, 138.4000), 1.77, 0.05)
          << "Circle at local (17.9130, 98.4000) r=1.77 must sit at its translated center "
          << "(77.9130, 138.4000); if this fails, the parsing stage regressed.";
    }
    {
        SCOPED_TRACE(
          "Scene B after-clip stage: clipped children must be cut by the TRANSLATED clip region.");
        const auto pts = collectVerts(pipeline.afterClip);
        ASSERT_FALSE(pts.empty());
        EXPECT_EQ(countOutsideL1(pts, 160.0, 140.0, 90.0, kClipTol), 0u)
          << "Every vertex must lie inside the TRANSLATED clip diamond (center (160,140)); "
          << "currently the clip mask stays in raw <defs> coordinates, so translated children "
          << "are cut by the UNTRANSFORMED diamond and fragments leak outside the plate.";
    }
    {
        SCOPED_TRACE("Scene B after-clip stage: circle must sit at its TRANSLATED center.");
        const auto pts = collectVerts(pipeline.afterClip);
        EXPECT_NEAR(minVertexDistance(pts, 204.6130, 135.1479), 1.78, 0.05)
          << "Circle at local (144.6130, 95.1479) r=1.78 must appear translated to "
          << "(204.6130, 135.1479).";
    }
    {
        SCOPED_TRACE("Scene B final stage (shape-only contract): noise must be fully absorbed "
                     "into the translated plate - final JSON is the plate ONLY.");
        SCOPED_TRACE(describeWorld(pipeline.finalWorld));
        ASSERT_EQ(pipeline.finalWorld.scene.size(), 1u)
          << "Interior noise must be merged into the exterior contour; with the buggy clip, "
          << "fragments outside the translated plate leak into the final JSON as separate "
          << "noise polygons.";
        ASSERT_EQ(pipeline.finalWorld.scene[0].elements.size(), 1u);
        const auto box = bboxOf(collectVerts(pipeline.finalWorld));
        ASSERT_TRUE(box.has_value());
        EXPECT_NEAR(box->minX, 70.0, kGeomTol) << "Translated plate spans x[70..250].";
        EXPECT_NEAR(box->maxX, 250.0, kGeomTol);
        EXPECT_NEAR(box->minY, 50.0, kGeomTol) << "Translated plate spans y[50..230].";
        EXPECT_NEAR(box->maxY, 230.0, kGeomTol);
        // Diamond with both diagonals = 180 -> area = 180 * 180 / 2 = 16200.
        EXPECT_NEAR(calculateTotalWorldArea(pipeline.finalWorld), 16200.0, 1e-2);
    }
}

// --- Regression: multiple <clipPath> siblings inside one <defs>. --------------------------
// issue/missing_clip_id.svg (ids auto-unique-1001..1005) used to trigger
// "Missing clipping mask was requested": parseSvgWorld registered only the FIRST <clipPath>
// child of a node ("1 <clipPath> per 1 <svg> is expected"), dropping every following sibling
// from the registry; their shapes leaked into defs as anonymous groups.

TEST_F(SvgIntegrationTest, MultipleClipPathsInDefsAreAllRegistered)
{
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="50">
  <defs>
    <clipPath clipPathUnits="userSpaceOnUse" id="a">
      <rect x="0" y="0" width="10" height="10" />
    </clipPath>
    <clipPath clipPathUnits="userSpaceOnUse" id="b">
      <rect x="20" y="0" width="10" height="10" />
    </clipPath>
  </defs>
  <g clip-path="url(#a)">
    <circle cx="5" cy="5" r="2" />
    <circle cx="25" cy="5" r="2" />
  </g>
  <g clip-path="url(#b)">
    <circle cx="25" cy="5" r="2" />
    <circle cx="5" cy="5" r="2" />
  </g>
</svg>)svg";

    const auto pipeline = runClipToFinalPipeline(svg);

    {
        SCOPED_TRACE("Both clipped groups must survive: every <clipPath> in <defs> stays "
                     "registered, not just the first one.");
        SCOPED_TRACE(describeWorld(pipeline.afterClip));
        ASSERT_EQ(pipeline.afterClip.scene.size(), 2u);

        // Group #a keeps only the circle inside [0..10]x[0..10].
        ASSERT_EQ(pipeline.afterClip.scene[0].elements.size(), 1u);
        const auto boxA = bboxOf(collectGroupVerts(pipeline.afterClip.scene[0]));
        ASSERT_TRUE(boxA.has_value());
        EXPECT_NEAR(boxA->minX, 3.0, kGeomTol);
        EXPECT_NEAR(boxA->maxX, 7.0, kGeomTol);
        EXPECT_NEAR(boxA->minY, 3.0, kGeomTol);
        EXPECT_NEAR(boxA->maxY, 7.0, kGeomTol);

        // Group #b keeps only the circle inside [20..30]x[0..10].
        ASSERT_EQ(pipeline.afterClip.scene[1].elements.size(), 1u);
        const auto boxB = bboxOf(collectGroupVerts(pipeline.afterClip.scene[1]));
        ASSERT_TRUE(boxB.has_value());
        EXPECT_NEAR(boxB->minX, 23.0, kGeomTol);
        EXPECT_NEAR(boxB->maxX, 27.0, kGeomTol);
        EXPECT_NEAR(boxB->minY, 3.0, kGeomTol);
        EXPECT_NEAR(boxB->maxY, 7.0, kGeomTol);
    }
}

// --- Regression: multiple <defs> siblings per node. ----------------------------------------
// Multiple <defs> blocks are valid SVG (no cardinality limit); the old "1 <defs> per <svg>"
// guard parsed every following sibling as regular scene geometry, so its contents RENDERED
// instead of staying in defs. The second block here also holds clipPath #b and a plain rect
// that must never appear in the output.

TEST_F(SvgIntegrationTest, MultipleDefsBlocksAreAllParsedAsDefs)
{
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="50">
  <defs>
    <clipPath clipPathUnits="userSpaceOnUse" id="a">
      <rect x="0" y="0" width="10" height="50" />
    </clipPath>
  </defs>
  <defs>
    <clipPath clipPathUnits="userSpaceOnUse" id="b">
      <rect x="30" y="0" width="10" height="50" />
    </clipPath>
    <rect x="80" y="0" width="10" height="50" fill="#ff0000" />
  </defs>
  <g clip-path="url(#a)">
    <rect x="0" y="0" width="100" height="50" />
  </g>
  <g clip-path="url(#b)">
    <rect x="0" y="0" width="100" height="50" />
  </g>
</svg>)svg";

    const auto pipeline = runClipToFinalPipeline(svg);

    {
        SCOPED_TRACE("Each clipped group survives against its own clipPath, including the one "
                     "defined in the SECOND <defs> block.");
        SCOPED_TRACE(describeWorld(pipeline.afterClip));
        ASSERT_EQ(pipeline.afterClip.scene.size(), 2u);

        const auto boxA = bboxOf(collectGroupVerts(pipeline.afterClip.scene[0]));
        ASSERT_TRUE(boxA.has_value());
        EXPECT_NEAR(boxA->minX, 0.0, kGeomTol);
        EXPECT_NEAR(boxA->maxX, 10.0, kGeomTol) << "Clip #a region is x[0..10].";

        const auto boxB = bboxOf(collectGroupVerts(pipeline.afterClip.scene[1]));
        ASSERT_TRUE(boxB.has_value());
        EXPECT_NEAR(boxB->minX, 30.0, kGeomTol) << "Clip #b region is x[30..40].";
        EXPECT_NEAR(boxB->maxX, 40.0, kGeomTol);
    }
    {
        SCOPED_TRACE("Final world: two 10x50 islands; the plain rect inside the second <defs> "
                     "must NOT render (it would add area 500 and reach x=90).");
        SCOPED_TRACE(describeWorld(pipeline.finalWorld));
        EXPECT_NEAR(calculateTotalWorldArea(pipeline.finalWorld), 1000.0, 1e-2);
        const auto box = bboxOf(collectVerts(pipeline.finalWorld));
        ASSERT_TRUE(box.has_value());
        EXPECT_NEAR(box->maxX, 40.0, kGeomTol) << "Defs contents rendered into the scene.";
    }
}

// Regression: a donut (evenodd path with a hole) must come out of the full pipeline as one
// stitched loop whose Green's-theorem integrals are exact. Raw concatenation of the rings used to
// yield area 6300 and centroid (50, 64.07) for this shape instead of the true 8400 / (50, 50).
TEST(SvgHoleStitchingTest, DonutKeepsExactAreaAndCentroidThroughFullPipeline)
{
    const std::string svg = R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
          <path fill-rule="evenodd" d="M0,0 L100,0 L100,100 L0,100 Z M30,30 L70,30 L70,70 L30,70 Z"/>
        </svg>)svg";

    std::stringstream ss(svg);
    // Mirror main.cpp: clip (no defs here, no-op) then union - the union pass is what resolves
    // the evenodd hole topology into an island with a hole ring.
    const auto world = SvgWorldTransformers()
                         .addTransformer(&clipByDefsTransformer)
                         .addTransformer(&unionElementsTransformer)
                         .buildSurroundingPolygons(loadSvgWorld(ss));

    // One island -> one group -> one entity -> one loop.
    ASSERT_EQ(world.scene.size(), 1u);
    ASSERT_EQ(world.scene[0].elements.size(), 1u);
    const auto *loop = std::get_if<Polyline>(&world.scene[0].elements[0].data);
    ASSERT_TRUE(loop) << "Finalized element must be a single Polyline.";

    // 4 outer + 4 hole + 2 bridge vertices (the slit duplicates its endpoints v and w).
    EXPECT_EQ(loop->size(), 10u);

    // Exact annulus area and centroid: the bridge cancels in every Green's-theorem integral, so
    // downstream mass/CoM computed from this loop stays correct.
    EXPECT_NEAR(std::abs(TestUtils::calculatePolygonArea(*loop)), 8400.0, 1e-6)
      << "True donut area is 100^2 - 40^2 = 8400.";
    const auto [cx, cy] = TestUtils::calculatePolygonCentroid(*loop);
    EXPECT_NEAR(cx, 50.0, 1e-6);
    EXPECT_NEAR(cy, 50.0, 1e-6);
}

// A circular hole (arc subpath under evenodd) must survive rasterization + union + stitching with
// exact annulus integrals: area = 100^2 - pi*20^2, centroid at the circle's center.
TEST(SvgHoleStitchingTest, CircularHoleKeepsExactIntegralsThroughFullPipeline)
{
    const std::string svg = R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
          <path fill-rule="evenodd" d="M0,0 L100,0 L100,100 L0,100 Z M30,50 a20,20 0 1,0 40,0 a20,20 0 1,0 -40,0 Z"/>
        </svg>)svg";

    std::stringstream ss(svg);
    const auto world = SvgWorldTransformers()
                         .addTransformer(&clipByDefsTransformer)
                         .addTransformer(&unionElementsTransformer)
                         .buildSurroundingPolygons(loadSvgWorld(ss));

    ASSERT_EQ(world.scene.size(), 1u);
    ASSERT_EQ(world.scene[0].elements.size(), 1u);
    const auto *loop = std::get_if<Polyline>(&world.scene[0].elements[0].data);
    ASSERT_TRUE(loop) << "Finalized element must be a single Polyline.";

    // The circle is rasterized with ELLIPSE_POINTS samples (default 1024); the polygonal area
    // deficit is ~0.01, so tight tolerances hold.
    const double exactArea = 100.0 * 100.0 - std::numbers::pi_v<double> * 20.0 * 20.0;
    EXPECT_NEAR(std::abs(TestUtils::calculatePolygonArea(*loop)), exactArea, 1.0);

    // Square and circle share the center (50,50), so the stitched centroid stays there too.
    const auto [cx, cy] = TestUtils::calculatePolygonCentroid(*loop);
    EXPECT_NEAR(cx, 50.0, 0.1);
    EXPECT_NEAR(cy, 50.0, 0.1);
}

// --- Circle/ellipse LOD degradation -------------------------------------------------------
// Policy: a circle/ellipse whose extent (2 * larger semi-axis) is below kLodFullSizeRatio
// (5%) of the scene's minimum dimension is tessellated as a 5..18-gon scaled by its relative
// extent instead of at full ELLIPSE_POINTS. --epoints stays the absolute ceiling; an unknown
// scene size (no viewBox/width/height on the root) disables degradation entirely.

TEST_F(SvgIntegrationTest, SmallCircleDegradesToLodBand)
{
    const EllipsePointsGuard guard{128};
    // r=1 in a 200x200 scene: extent ratio 1% -> grain-level dot, must NOT get 128 points.
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
  <circle cx="100" cy="100" r="1" />
</svg>)svg";

    const auto pts = collectVerts(createPureWorld(svg));
    SCOPED_TRACE("Circle r=1 in 200x200 scene with --epoints 128.");
    ASSERT_EQ(pts.size(), 8u) << "Extent ratio 1% -> t=0.2 -> 5 + round(0.2*13) = 8 segments.";
    EXPECT_GE(pts.size(), 5u);
    EXPECT_LE(pts.size(), 18u);
}

TEST_F(SvgIntegrationTest, LargeCircleKeepsFullQuality)
{
    const EllipsePointsGuard guard{128};
    // r=40 in a 100x100 scene: extent ratio 80% -> a real shape, full quality required.
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <circle cx="50" cy="50" r="40" />
</svg>)svg";

    const auto pts = collectVerts(createPureWorld(svg));
    SCOPED_TRACE("Circle r=40 in 100x100 scene with --epoints 128.");
    EXPECT_EQ(pts.size(), 128u) << "Extent ratio >= 5% must keep the requested ELLIPSE_POINTS.";
}

TEST_F(SvgIntegrationTest, UnknownSceneSizeKeepsFullQuality)
{
    const EllipsePointsGuard guard{128};
    // No viewBox/width/height on the root: scene size unknown, degradation must stay off
    // (and must not leak a stale SCENE_MIN_DIM from a previously loaded document).
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg">
  <circle cx="100" cy="100" r="1" />
</svg>)svg";

    const auto pts = collectVerts(createPureWorld(svg));
    SCOPED_TRACE("Circle r=1, root <svg> declares no size.");
    EXPECT_EQ(pts.size(), 128u) << "Without a scene reference the engine must not guess and "
                                   "degrade; full ELLIPSE_POINTS applies.";
}

TEST_F(SvgIntegrationTest, EpointsRemainsTheAbsoluteCeiling)
{
    const EllipsePointsGuard guard{6};
    // The user asked for 6 points per circle; the LOD band would say 8 for this size,
    // but the ceiling must win: degradation only ever lowers the requested count.
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
  <circle cx="100" cy="100" r="1" />
</svg>)svg";

    const auto pts = collectVerts(createPureWorld(svg));
    SCOPED_TRACE("Circle r=1 in 200x200 scene with --epoints 6.");
    EXPECT_EQ(pts.size(), 6u) << "LOD may only LOWER the segment count, never raise it above "
                                 "the requested ELLIPSE_POINTS.";
}

TEST_F(SvgIntegrationTest, LodThresholdIsInclusiveAtFivePercent)
{
    const EllipsePointsGuard guard{128};
    // Just below the threshold: extent 9.8/200 = 4.9% -> top of the band (16 segments).
    const std::string below = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
  <circle cx="100" cy="100" r="4.9" />
</svg>)svg";
    // Exactly at the threshold: extent 10/200 = 5.0% -> full quality.
    const std::string at = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
  <circle cx="100" cy="100" r="5" />
</svg>)svg";

    SCOPED_TRACE("LOD threshold boundary in a 200x200 scene with --epoints 128.");
    EXPECT_EQ(collectVerts(createPureWorld(below)).size(), 18u)
      << "Extent 4.9% (< 5%) must land on the top of the degradation band (18 segments).";
    EXPECT_EQ(collectVerts(createPureWorld(at)).size(), 128u)
      << "Extent exactly 5% must keep full quality (threshold is inclusive).";
}

TEST_F(SvgIntegrationTest, ViewBoxWinsOverWidthHeightForLodReference)
{
    const EllipsePointsGuard guard{128};
    // viewBox (user space) says 100x100; width/height say 1000x1000. The circle r=4 has
    // extent ratio 8% against the viewBox -> full quality; against width/height it would be
    // 0.8% -> degraded. The viewBox must win.
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="1000" height="1000" viewBox="0 0 100 100">
  <circle cx="50" cy="50" r="4" />
</svg>)svg";

    const auto pts = collectVerts(createPureWorld(svg));
    SCOPED_TRACE("viewBox 0 0 100 100 vs width/height 1000, circle r=4, --epoints 128.");
    EXPECT_EQ(pts.size(), 128u) << "The viewBox defines the authoritative user space for the LOD "
                                   "reference; width/height must not override it.";
}

TEST_F(SvgIntegrationTest, LengthUnitSuffixesAreParsedForLodReference)
{
    const EllipsePointsGuard guard{128};
    // "200mm"/"100mm" carry unit suffixes; the reference must still resolve to min(200,100)=100
    // so r=1 (extent ratio 2%) degrades into the band instead of staying at full quality.
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200mm" height="100mm">
  <circle cx="50" cy="50" r="1" />
</svg>)svg";

    const auto pts = collectVerts(createPureWorld(svg));
    SCOPED_TRACE("width=200mm height=100mm, circle r=1, --epoints 128.");
    ASSERT_EQ(pts.size(), 10u) << "Unit suffixes must be parsed: extent ratio 2% -> "
                                  "5 + round(0.4*13) = 10 segments.";
    EXPECT_GE(pts.size(), 5u);
    EXPECT_LE(pts.size(), 18u);
}

// --- fill="none" paint policy (issue/fill_none) -----------------------------------------------
// A shape whose own `fill` is "none" paints no fill: in renderable scene space it must produce
// NO geometry at all (solidifying it would add mass and shift the CoM downstream). Strokes are
// out of scope for this fill-geometry compiler, so stroke-only shapes are dropped entirely.
// <defs>/<clipPath>/<mask> content is exempt: clip paths use raw geometry regardless of paint.

TEST_F(SvgIntegrationTest, NoneFillCircleProducesNoGeometry)
{
    // Minimal repro from the issue: a no-paint circle used to compile to a solid disc identical
    // to the default-fill control (n=128, area=314 at --epoints 128).
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <circle cx="50" cy="50" r="10" fill="none"/>
</svg>)svg";

    const auto world = createPureWorld(svg);
    SCOPED_TRACE("fill='none' circle, no stroke.");
    EXPECT_TRUE(world.scene.empty()) << "A fill='none' shape must not create any scene group.";
    EXPECT_NEAR(calculateTotalWorldArea(world), 0.0, 1e-9);
}

TEST_F(SvgIntegrationTest, NoneFillStrokeOnlyPathProducesNoGeometry)
{
    // The stroke is decorative ink this compiler cannot represent; dropping the shape entirely
    // is the specified behavior (a thin stroke ring would be an approximation, not a fill).
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <path d="M 10 90 C 10 10 90 90 90 10" fill="none" stroke="black" stroke-width="2"/>
</svg>)svg";

    const auto world = createPureWorld(svg);
    SCOPED_TRACE("Stroke-only open path with fill='none' (bezier.svg shape, filled variant kept "
                 "as the flattening fixture).");
    EXPECT_TRUE(world.scene.empty());
    EXPECT_NEAR(calculateTotalWorldArea(world), 0.0, 1e-9);
}

TEST_F(SvgIntegrationTest, InlineStyleNoneFillFollowsCssCascade)
{
    // `style` declarations override presentation attributes (same cascade as mask paint
    // resolution): style="fill:none" beats fill="black", and style="fill:black" beats
    // fill="none".
    const std::string styleWinsNone = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <circle cx="50" cy="50" r="10" fill="black" style="fill:none"/>
</svg>)svg";
    const std::string styleWinsSolid = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <circle cx="50" cy="50" r="10" fill="none" style="fill:black"/>
</svg>)svg";

    SCOPED_TRACE("style='fill:none' over fill='black'.");
    EXPECT_TRUE(createPureWorld(styleWinsNone).scene.empty())
      << "The inline style declares fill:none - the shape paints nothing.";

    SCOPED_TRACE("style='fill:black' over fill='none'.");
    const auto world = createPureWorld(styleWinsSolid);
    EXPECT_NEAR(calculateTotalWorldArea(world), std::numbers::pi_v<double> * 100.0, 1.0)
      << "The inline style declares a real paint - the shape is solid (r=10 disc).";
}

TEST_F(SvgIntegrationTest, ClipPathChildWithNoneFillStillProvidesGeometry)
{
    // Clip paths use the RAW geometry of their children regardless of paint (SVG 1.1: fill and
    // stroke have no effect on clipPath children). The fill="none" drop policy must stay
    // confined to renderable scene space, or this clip would silently become identity.
    const std::string svg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <defs>
    <clipPath id="half">
      <rect x="0" y="0" width="50" height="100" fill="none"/>
    </clipPath>
  </defs>
  <g clip-path="url(#half)">
    <rect x="0" y="0" width="100" height="100"/>
  </g>
</svg>)svg";

    std::stringstream ss(svg);
    const auto world = SvgWorldTransformers()
                         .addTransformer(&clipByDefsTransformer)
                         .buildSurroundingPolygons(loadSvgWorld(ss));
    SCOPED_TRACE("clipPath child rect has fill='none'; it must still clip by its geometry.");
    EXPECT_NEAR(calculateTotalWorldArea(world), 5000.0, 1e-6)
      << "The subject must be clipped to the left half (50x100). An empty clip region would "
      << "flow into intersectWithMasks as identity and leave the full 100x100 rect.";
}

} // namespace Test
