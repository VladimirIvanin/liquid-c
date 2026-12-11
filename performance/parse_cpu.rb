# frozen_string_literal: true

require "digest"
require "rbconfig"

module ParseCPU
  ROOT = File.expand_path("..", __dir__)
  INPUTS = File.expand_path(ENV.fetch("PARSE_CPU_INPUTS", File.join(ROOT, "tmp/bench-warn")))
  RUBY = ENV.fetch("PARSE_CPU_RUBY", File.join(INPUTS, "runtime32/bin/ruby"))
  OUTPUT = File.realpath(ENV.fetch("PARSE_CPU_DIR", File.join(ROOT, "tmp/parse-cpu")))
  MODERN = File.expand_path(ENV.fetch(
    "PARSE_CPU_LIQUID",
    File.join(ROOT, "tmp/bundle33/ruby/3.3.0/bundler/gems/liquid-4e39ae4cc3da"),
  ))
  OPTIONS = { error_mode: :warn, line_numbers: true }.freeze

  class << self
    def feature!(name, path)
      holders = $LOADED_FEATURES.select { |feature| feature.end_with?("/#{name}") }
      expected = File.realpath(path)
      loaded = holders.map { |feature| File.realpath(feature) }
      raise "Expected #{expected}, loaded #{holders.inspect}" unless loaded == [expected]

      expected
    end

    def load_engine(label, version)
      ruby = File.realpath(RbConfig.ruby)
      expected_ruby = File.realpath(RUBY)
      jit = defined?(RubyVM::YJIT) && RubyVM::YJIT.enabled?
      raise RUBY_DESCRIPTION unless ruby == expected_ruby && RUBY_ENGINE == "ruby" && RUBY_VERSION == "3.2.11" && !jit
      raise "GC disabled" if GC.enable

      legacy = label == "legacy"
      build = File.join(OUTPUT, "build", label)
      liquid = legacy ? File.join(INPUTS, "legacy/liquid-4.0.3") : MODERN
      if legacy
        Object.define_method(:tainted?) { false } unless Object.method_defined?(:tainted?)
        String.define_method(:untaint) { self } unless String.method_defined?(:untaint)
        gem("strscan", "3.0.5")
        scanner = Gem.loaded_specs.fetch("strscan").full_gem_path
        scanner_version = "3.0.5"
      else
        scanner = File.join(OUTPUT, "build/strscan")
        scanner_version = "3.1.2"
        $LOAD_PATH.unshift(scanner, File.join(scanner, "lib"))
      end

      require "strscan"
      scan_binary = feature!("strscan.so", File.join(scanner, legacy ? "lib/strscan.so" : "strscan.so"))
      raise StringScanner::Version unless StringScanner::Version == scanner_version

      decimal_dir = File.join(OUTPUT, "build/bigdecimal")
      $LOAD_PATH.unshift(decimal_dir, File.join(decimal_dir, "lib"))
      require "bigdecimal"
      bigdecimal = feature!("bigdecimal.so", File.join(decimal_dir, "bigdecimal.so"))
      raise BigDecimal::VERSION unless BigDecimal::VERSION == "4.1.3"

      $LOAD_PATH.unshift(File.join(liquid, "lib"))
      require "liquid"
      liquid_path = feature!("liquid.rb", File.join(liquid, "lib/liquid.rb"))
      raise Liquid::VERSION unless Liquid::VERSION == (legacy ? "4.0.3" : "5.14.0")

      unless label == "pure"
        spec = Gem::Specification.new("liquid", Liquid::VERSION)
        spec.full_gem_path = liquid
        Gem.loaded_specs["liquid"] = spec
        $LOAD_PATH.unshift(File.join(build, "lib"), build)
        require "liquid/c"
        ext_path = feature!("liquid_c.so", File.join(build, "liquid_c.so"))
        wrapper = feature!("liquid/c.rb", File.join(build, "lib/liquid/c.rb"))
        raise "Expected C #{version} enabled" unless Liquid::C.enabled && Liquid::C::VERSION == version
      end
      if label == "pure" &&
          (defined?(Liquid::C) || $LOADED_FEATURES.any? { |feature| feature.end_with?("/liquid_c.so") })
        raise "C unexpectedly present"
      end

      affinity = File.read("/proc/self/status")[/^Cpus_allowed_list:\s*(\S+)/, 1]
      raise "Expected one CPU, got #{affinity}" unless affinity&.match?(/\A\d+\z/)

      {
        ruby: RUBY_DESCRIPTION,
        ruby_path: ruby,
        ruby_abi: RbConfig::CONFIG.fetch("ruby_version"),
        yjit: !!jit,
        gc_enabled: true,
        cpu: Integer(affinity),
        error_mode: :warn,
        line_numbers: true,
        liquid: Liquid::VERSION,
        liquid_path: liquid_path,
        strscan: StringScanner::Version,
        strscan_path: scan_binary,
        bigdecimal: bigdecimal && BigDecimal::VERSION,
        bigdecimal_path: bigdecimal,
        extension: ext_path,
        extension_sha256: ext_path && Digest::SHA256.file(ext_path).hexdigest,
        extension_version: ext_path && Liquid::C::VERSION,
        wrapper: wrapper,
      }
    end

    def fixtures
      require_relative "workloads"
      fixtures = benchmark_fixtures.select { |fixture| fixture.fetch("id").start_with?("short_lookups/") }
      fixtures << JSON.parse(File.read(File.join(__dir__, "parse_cpu_catalog.json")))
      [
        ["empty", "", {}, ""],
        ["text", "Hello, Liquid!\n", {}, "Hello, Liquid!\n"],
        ["lookup", "{{ item.title }}", { "item" => { "title" => "x" } }, "x"],
        ["if", "{% if true %}x{% endif %}", {}, "x"],
        ["for", "{% for item in items %}x{% endfor %}", { "items" => [1, 2] }, "xx"],
      ].each do |id, source, assigns, expected|
        fixtures << { "id" => "control/#{id}", "source" => source, "assigns" => assigns, "expected" => expected }
      end
      fixtures
    end

    def verify(fixture)
      prepared = Liquid::Template.parse(fixture.fetch("source"), OPTIONS)
      result = prepared.render!(fixture.fetch("assigns"))
      raise "#{fixture.fetch("id")}: #{result.inspect}, warnings #{prepared.warnings.inspect}" unless
        result == fixture.fetch("expected") && prepared.warnings.empty?

      prepared
    end

    def measure(operation, iterations, warmup)
      warmup.times { operation.call }
      Array.new(5) do
        GC.start
        objects = GC.stat(:total_allocated_objects)
        collections = GC.count
        start = Process.clock_gettime(Process::CLOCK_PROCESS_CPUTIME_ID, :nanosecond)
        iterations.times { operation.call }
        elapsed = Process.clock_gettime(Process::CLOCK_PROCESS_CPUTIME_ID, :nanosecond) - start
        {
          cpu_us: elapsed.fdiv(iterations * 1000),
          objects: (GC.stat(:total_allocated_objects) - objects).fdiv(iterations),
          collections: GC.count - collections,
        }
      end
    end

    def run
      label, version, phase, scope, count, warmup = ARGV
      metadata = load_engine(label, version)
      require "json"
      puts JSON.generate(meta: metadata)
      chosen = fixtures.select do |item|
        scope == "all" || (scope == "criteria" && !item.fetch("id").start_with?("control/")) ||
          item.fetch("id") == scope
      end
      raise "No fixtures for #{scope}" if chosen.empty?

      chosen.each do |fixture|
        prepared = verify(fixture)
        source, assigns = fixture.values_at("source", "assigns")
        operation = case phase
        when "parse" then -> { Liquid::Template.parse(source, OPTIONS) }
        when "render" then -> { prepared.render!(assigns) }
        when "parse_render" then -> { Liquid::Template.parse(source, OPTIONS).render!(assigns) }
        else raise "Unknown phase #{phase}"
        end
        stats = {}
        if label != "pure" && Liquid::C.const_defined?(:NativeParser)
          Liquid::Template.parse(source, OPTIONS.merge(native_parser_stats: stats))
        end
        puts JSON.generate(
          fixture: fixture.fetch("id"),
          fixture_sha256: Digest::SHA256.hexdigest(JSON.generate(fixture)),
          phase: phase,
          iterations: Integer(count),
          warmup: Integer(warmup),
          root: prepared.root.class.name,
          body: prepared.root.instance_variable_get(:@body)&.class&.name,
          parser_stats: stats,
          samples: measure(operation, Integer(count), Integer(warmup)),
        )
      end
    end
  end
end

ParseCPU.run if $PROGRAM_NAME == __FILE__
