/*
 * WiVRn VR streaming
 * Copyright (C) 2023  Guillaume Meunier <guillaume.meunier@centraliens.net>
 * Copyright (C) 2023  Patrick Nicolas <patricknicolas@laposte.net>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#pragma once

#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <string>
#include <tuple>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#include <jni.h>
#include <spdlog/spdlog.h>
#include <type_traits>

#ifdef __ANDROID__
// Device API level, read from the system property. Reading it through JNI
// (android.os.Build$VERSION.SDK_INT) aborts the process on API < 26 when the field is accessed
// from a thread that did not load the class, so native code must not depend on JNI for this.
inline int android_api_level()
{
	char value[PROP_VALUE_MAX];
	__system_property_get("ro.build.version.sdk", value);
	return std::atoi(value);
}
#endif

namespace jni
{
class jni_thread
{
	JNIEnv * jni_env = nullptr;
	JavaVM * vm = nullptr;

	jni_thread() = default;
	~jni_thread()
	{
		if (vm)
			vm->DetachCurrentThread();
	}

	static jni_thread & instance()
	{
		thread_local jni_thread inst;
		return inst;
	}

public:
	static JNIEnv & env()
	{
		auto res = instance().jni_env;
		assert(res);
		return *res;
	}

	// The VM of this process, recorded whenever a thread is attached with an explicit
	// JavaVM pointer (the main thread does that at startup).
	static JavaVM *& process_vm()
	{
		static JavaVM * vm = nullptr;
		return vm;
	}

	// Attach the calling thread to the process VM. Callers that have no JavaVM/JNIEnv at
	// hand (render threads, worker threads) use this; setup_thread(nullptr) would be
	// ambiguous between the pointer overloads below.
	static void setup_thread()
	{
		auto & inst = instance();
		if (inst.jni_env)
			return;

		JavaVM * vm = process_vm();
		if (not vm)
		{
			spdlog::warn("Cannot attach thread to the JVM: no VM recorded in this process");
			return;
		}

		setup_thread(vm);
	}

	static void setup_thread(JavaVM * vm)
	{
		auto & inst = instance();
		if (inst.vm)
			return;
		inst.vm = vm;
		inst.vm->AttachCurrentThread(&inst.jni_env, nullptr);
		process_vm() = vm;
	}

	static void setup_thread(JNIEnv * env)
	{
		auto & inst = instance();
		inst.jni_env = env;
		JavaVM * vm = nullptr;
		env->GetJavaVM(&vm);
		process_vm() = vm;
	}

	static void detach()
	{
		instance() = jni_thread();
	}
};

struct Void
{
	static std::string type()
	{
		return "V";
	}
	constexpr static const auto call_method = &_JNIEnv::CallVoidMethod;
	constexpr static const auto call_static_method = &_JNIEnv::CallStaticVoidMethod;
};

struct Int
{
	constexpr static auto static_field = &_JNIEnv::GetStaticIntField;
	constexpr static auto obj_field = &_JNIEnv::GetIntField;
	constexpr static const auto call_method = &_JNIEnv::CallIntMethod;
	constexpr static const auto call_static_method = &_JNIEnv::CallStaticIntMethod;

	static std::string type()
	{
		return "I";
	}

	int value;

	int handle() const
	{
		return value;
	}

	operator int() const
	{
		return value;
	}
};

namespace details
{

struct deleter
{
	void operator()(jobject j)
	{
		jni_thread::env().DeleteGlobalRef(j);
	}
	void operator()(jobjectArray j)
	{
		jni_thread::env().DeleteGlobalRef(j);
	}
};

template <typename... Args>
std::string build_type(Args &&... args)
{
	return (std::string() + ... + std::remove_cvref_t<Args>::type());
}

template <size_t N>
struct string_literal
{
	constexpr string_literal(const char (&str)[N])
	{
		std::copy_n(str, N, value);
	};
	char value[N];
};

inline auto handle()
{
	return std::tuple<>();
}

template <typename T, typename... Args>
auto handle(const T & t, Args &&... args)
{
	return std::tuple_cat(std::make_tuple(t.handle()), handle(std::forward<Args>(args)...));
}

template <typename T>
struct type_map
{
	using type = T;
};

template <>
struct type_map<void>
{
	using type = jni::Void;
};

template <>
struct type_map<int>
{
	using type = jni::Int;
};

template <typename T>
using type_map_t = type_map<T>::type;

// References created during a JNI call (the class from GetObjectClass, the object
// returned by Call*Method, strings) belong to the current native frame. A thread that
// never returns to Java - a render loop - never unwinds that frame, so 512 of them abort
// the process with "JNI ERROR (app bug): local reference table overflow (max=512)".
// Pushing a frame around each call releases them.
struct local_frame
{
	explicit local_frame(int capacity = 16)
	{
		jni_thread::env().PushLocalFrame(capacity);
	}
	local_frame(const local_frame &) = delete;
	local_frame & operator=(const local_frame &) = delete;
	~local_frame()
	{
		jni_thread::env().PopLocalFrame(nullptr);
	}
};

// Marks a global reference that the wrapper is meant to adopt instead of creating its
// own: the producer has already globalised a local and released it, so the wrapper must
// not NewGlobalRef a second time (that would leak one global per construction).
struct adopted_global
{
	jobject ref;
};

void handle_java_exception();

} // namespace details

struct klass
{
	std::unique_ptr<std::remove_pointer_t<jclass>, details::deleter> self;

	operator jclass()
	{
		return self.get();
	}

	template <typename T>
	klass(T & instance)
	{
		auto & env = jni_thread::env();
		jclass local = env.GetObjectClass(instance);
		self.reset((jclass)env.NewGlobalRef(local));
		// GetObjectClass returns a local reference: on a thread that never returns to
		// Java (the render loop) locals are never freed implicitly, and 512 of them
		// abort the process with "local reference table overflow".
		env.DeleteLocalRef(local);
		assert(self.get());
	}

	klass(const char * name)
	{
		auto & env = jni_thread::env();
		jclass local = env.FindClass(name);
		self.reset((jclass)env.NewGlobalRef(local));
		env.DeleteLocalRef(local);
		assert(self.get());
	}

	template <typename T>
	T field(const std::string & name)
	{
		auto & env = jni_thread::env();
		details::local_frame frame;
		jfieldID id = env.GetStaticFieldID(*this, name.c_str(), T::type().c_str());
		return T((env.*T::static_field)(*this, id));
	}

	template <typename R, typename... Args>
	auto call(const char * method, Args &&... args)
	{
		using R1 = details::type_map_t<R>;
		auto & env = jni_thread::env();
		details::local_frame frame;
		std::string signature = "(" + details::build_type(args...) + ")" + R1::type();
		auto method_id = env.GetStaticMethodID(self.get(), method, signature.c_str());
		assert(method_id);
		auto handles = details::handle(std::forward<Args>(args)...);
		return R(std::apply([&](auto &... t) {
			if constexpr (std::is_void_v<R>)
			{
				(env.*R1::call_static_method)(*this, method_id, t...);
				details::handle_java_exception();
			}
			else
			{
				auto res = (env.*R1::call_static_method)(*this, method_id, t...);
				details::handle_java_exception();
				return res;
			}
		},
		                    handles));
	}

	template <typename R, typename... Args>
	auto method(const char * method, Args &&... args)
	{
		using R1 = details::type_map_t<R>;
		auto & env = jni_thread::env();
		std::string signature = "(" + details::build_type(args...) + ")" + R1::type();
		auto method_id = env.GetMethodID(self.get(), method, signature.c_str());
		assert(method_id);
		return method_id;
	}
};

struct Bool
{
	static std::string type()
	{
		return "Z";
	}
	constexpr static const auto call_method = &_JNIEnv::CallBooleanMethod;
	constexpr static const auto call_static_method = &_JNIEnv::CallStaticBooleanMethod;

	bool value;

	int handle() const
	{
		return value;
	}

	operator bool() const
	{
		return value;
	}
};

template <details::string_literal Type>
struct object
{
	static std::string type()
	{
		return std::string("L") + Type.value + ";";
	}
	std::unique_ptr<std::remove_pointer_t<jobject>, details::deleter> self;

	constexpr static auto obj_field = &_JNIEnv::GetObjectField;
	constexpr static const auto call_method = &_JNIEnv::CallObjectMethod;
	constexpr static const auto call_static_method = &_JNIEnv::CallStaticObjectMethod;

	object(jobject o)
	{
		auto & env = jni_thread::env();
		// o may be a local reference (FindClass/NewObject/Call*Method) or an existing
		// global one (application::activity()), so it is not deleted here; callers that
		// hand over a local they own get it released by the local_frame in call().
		if (o)
			self.reset(env.NewGlobalRef(o));
	}

	object(details::adopted_global g)
	{
		if (g.ref)
			self.reset(g.ref);
	}

	template <typename R, typename... Args>
	auto call(const char * method, Args &&... args)
	{
		using R1 = details::type_map_t<R>;
		auto & env = jni_thread::env();
		details::local_frame frame;
		std::string signature = "(" + details::build_type(args...) + ")" + R1::type();
		auto method_id = env.GetMethodID(klass(), method, signature.c_str());
		assert(method_id);
		auto handles = details::handle(std::forward<Args>(args)...);
		return R(std::apply([&](auto &... t) {
			if constexpr (std::is_void_v<R>)
			{
				(env.*R1::call_method)(*this, method_id, t...);
				details::handle_java_exception();
			}
			else
			{
				auto res = (env.*R1::call_method)(*this, method_id, t...);
				details::handle_java_exception();
				return res;
			}
		},
		                    handles));
	}

	template <typename R, typename... Args>
	auto call(jmethodID method_id, Args &&... args)
	{
		using R1 = details::type_map_t<R>;
		auto & env = jni_thread::env();
		details::local_frame frame;
		assert(method_id);
		auto handles = details::handle(std::forward<Args>(args)...);
		return R(std::apply([&](auto &... t) {
			if constexpr (std::is_void_v<R>)
			{
				(env.*R1::call_method)(*this, method_id, t...);
				details::handle_java_exception();
			}
			else
			{
				auto res = (env.*R1::call_method)(*this, method_id, t...);
				details::handle_java_exception();
				return res;
			}
		},
		                    handles));
	}

	template <typename T>
	T field(const std::string & name)
	{
		auto & env = jni_thread::env();
		jfieldID id = env.GetFieldID(klass(), name.c_str(), T::type().c_str());
		return T((env.*T::obj_field)(*this, id));
	}

	jobject handle() const
	{
		return *this;
	}

	operator jobject() const
	{
		return self.get();
	}

	klass klass()
	{
		return *this;
	}
};

template <details::string_literal Type, typename... Args>
static object<Type> new_object(Args &&... args)
{
	auto & env = jni_thread::env();
	details::local_frame frame;
	auto klass = jni::klass(Type.value);
	std::string signature = "(" + details::build_type(args...) + ")V";
	auto method_id = env.GetMethodID(klass, "<init>", signature.c_str());
	assert(method_id);
	auto handles = details::handle(std::forward<Args>(args)...);
	return object<Type>(std::apply([&](auto &... t) {
		auto res = env.NewObject(klass, method_id, t...);
		details::handle_java_exception();
		return res;
	},
	                               handles));
}

using string_t = object<"java/lang/String">;

struct string : public string_t
{
	using string_t::type;
	constexpr static auto static_field = &_JNIEnv::GetStaticObjectField;
	constexpr static auto obj_field = &_JNIEnv::GetObjectField;

	operator jstring()
	{
		return (jstring)self.get();
	}

	// NewStringUTF hands out a local reference: globalise it and release it, otherwise
	// every string built on a thread that never returns to Java leaks one.
	static jobject global_string(const char * str)
	{
		auto & env = jni_thread::env();
		jstring local = env.NewStringUTF(str);
		jobject global = local ? env.NewGlobalRef(local) : nullptr;
		env.DeleteLocalRef(local);
		return global;
	}

	string(const char * str) :
	        string_t(details::adopted_global{global_string(str)}) {}
	string(jobject j) :
	        string_t(j) {}

	operator std::string()
	{
		auto & env = jni_thread::env();
		const char * dataString_c = env.GetStringUTFChars(*this, NULL);
		std::string res = dataString_c;
		env.ReleaseStringUTFChars(*this, dataString_c);
		return res;
	}
};

template <typename T>
struct array
{
	static std::string type()
	{
		return std::string("[") + T::type();
	}

	std::unique_ptr<std::remove_pointer_t<jobjectArray>, details::deleter> self;

	auto handle() const
	{
		return self.get();
	}

	array(jobject a)
	{
		auto & env = jni_thread::env();
		if (a)
			self.reset((jobjectArray)env.NewGlobalRef(a));
	}

	constexpr static auto call_method = &_JNIEnv::CallObjectMethod;
	constexpr static auto call_static_method = &_JNIEnv::CallStaticObjectMethod;

	size_t size() const
	{
		return self ? size_t(jni_thread::env().GetArrayLength(self.get())) : 0;
	}

	auto operator[](size_t index) const
	{
		details::local_frame frame;
		return T(jni_thread::env().GetObjectArrayElement(self.get(), jsize(index)));
	}

	array(T & element)
	{
		auto & env = jni_thread::env();
		self.reset((jobjectArray)env.NewGlobalRef(env.NewObjectArray(1, element.klass(), element)));
	}
};

} // namespace jni
